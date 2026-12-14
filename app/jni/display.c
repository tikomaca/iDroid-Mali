// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef _GNU_SOURCE
#define _GNU_SOURCE  // cpu_set_t / sched_setaffinity below
#endif

// The app's end of the display link (kernel/display_link.h): the panel's pictures arrive as
// AHardwareBuffers the GPU drew into, and each becomes the buffer of a layer over the panel's
// view, which SurfaceFlinger composes or scans out as it is. Nothing
// is copied: not into this process, not into a bitmap.
//
// Java (DisplayLink) says what the layer lies on and where; a thread here serves the link.
#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <jni.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <sys/un.h>
#include <unistd.h>

#include "../../kernel/display_link.h"
#include "upscale.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "iDroid", __VA_ARGS__)

enum { kBuffers = 16 };
struct Buffer {
  uint64_t id;
  AHardwareBuffer* buffer;
  uint32_t width, height;
};

// The layer, held by the surface it lies on and by each transaction whose end is yet to come
// (ASurfaceControl_acquire is Android 12's; this runs from 10).
struct Layer {
  ASurfaceControl* control;
  int holds;  // guarded by g_lock
};

static void layer_drop(struct Layer* layer) {  // g_lock held
  if (--layer->holds) return;
  ASurfaceControl_release(layer->control);
  free(layer);
}

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
// Changing the connection takes g_lock and then g_client_lock. The per-buffer callback only
// takes g_client_lock, since the compositor can also call it during a transaction.
static pthread_mutex_t g_client_lock = PTHREAD_MUTEX_INITIALIZER;
// Guarded by g_lock.
static ANativeWindow* g_window;      // the host window of g_parent (null when g_parent is a SurfaceView's)
static ASurfaceControl* g_parent;    // what the layer lies on
static int g_parent_owned;           // g_parent is ours (a window host layer), not the view's
static struct Layer* g_layer;
static int g_left, g_top, g_width, g_height;  // the panel's rectangle on the surface
static int g_shown = 1;                       // the panel is on
static float g_alpha = 0;                     // how much the layer shows (Java's boot animation is under it)
static int64_t g_frames;                      // frames the host has sent, all told
static int g_client = -1;                     // the host's connection
static uint32_t g_generation;                 // of g_client
static int g_on_screen;                       // a frame of this client's is the layer's buffer
static int g_layer_shown;                     // the layer's buffer has completed its first transaction
static uint32_t g_on_screen_seq;
static uint32_t g_frame_width, g_frame_height;  // of the frame on the screen
static int g_size_changed;                     // the frames' size is not the one last told
static struct Buffer g_buffers[kBuffers];
static int g_started;
static float g_rate;      // the pictures a second the layer gets at most (0: not said)
static float g_rate_set;  // what the layer was last told
// PunkVI 2.4's upscaler: off until the panel says otherwise (DisplayLink.setScale). The
// pass draws each frame into a pool buffer of the panel's own resolution; those carry ids
// of their own (id >> 32 == 0x55525343, 'RSC'), which this file's buffer table holds the
// same way it holds the host's, except they are never released to the host: the pool is
// this process's and the upscaler recycles it.
static int g_upscale;  // asked for (the pass itself can still be off: upscale_frame says no)

// The layer's frame rate goes with the next transaction where it changed (g_lock held).
// Prefer Android 12's ASurfaceTransaction_setFrameRateWithChangeStrategy so the panel holds
// iOS's rate (e.g. 120 Hz) even when the picture stands still; fall back to Android 11's call.
// The app's DisplayLink, told when the pictures' size changes (the panel lays out by it, and
// under hardware rendering its frames never reach the view's bitmap to say it themselves).
static JavaVM* g_vm;
static jclass g_display_link;
static jmethodID g_on_frame_size;
static jmethodID g_on_layer_shown;


// Android ADPF (API 33+ / 35+): resolved dynamically so this library still loads on Android 10+.
typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;
static APerformanceHintManager* (*g_hint_mgr)(void);
static APerformanceHintSession* (*g_hint_create)(APerformanceHintManager*, const int32_t*, size_t, int64_t);
static int (*g_hint_update_target)(APerformanceHintSession*, int64_t);
static int (*g_hint_report_work)(APerformanceHintSession*, int64_t);
static APerformanceHintSession* g_hint_session;
static int64_t g_hint_target_ns = 8333333LL;  // 120 Hz default until iOS reports its rate (g_lock)
static int64_t g_hint_applied_ns;             // the target the session was told (listener thread)

static int64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void hint_init_for_tid(int32_t tid) {
  static int looked;
  if (!looked) {
    looked = 1;
    g_hint_mgr = (APerformanceHintManager* (*)(void))dlsym(RTLD_DEFAULT, "APerformanceHint_getManager");
    g_hint_create = (APerformanceHintSession* (*)(APerformanceHintManager*, const int32_t*, size_t, int64_t))
        dlsym(RTLD_DEFAULT, "APerformanceHint_createSession");
    g_hint_update_target = (int (*)(APerformanceHintSession*, int64_t))
        dlsym(RTLD_DEFAULT, "APerformanceHint_updateTargetWorkDuration");
    g_hint_report_work = (int (*)(APerformanceHintSession*, int64_t))
        dlsym(RTLD_DEFAULT, "APerformanceHint_reportActualWorkDuration");
  }
  if (!g_hint_mgr || !g_hint_create || g_hint_session) return;
  APerformanceHintManager* mgr = g_hint_mgr();
  if (!mgr) return;
  int64_t target = g_rate > 10.0f ? (int64_t)(1000000000.0 / g_rate) : g_hint_target_ns;
  g_hint_target_ns = target;
  g_hint_session = g_hint_create(mgr, &tid, 1, target);
  if (g_hint_session) {
    g_hint_applied_ns = target;
    LOGI("display link: ADPF hint session active (target %lld ns)", (long long)target);
  }
}

// This revision uses the Android 13+ work-duration session API and omits the
// Android 16 workload-increase hint (APerformanceHint_notifyWorkloadIncrease).
// The layer's frame rate goes with the next transaction where it changed (g_lock held).
// Prefer Android 12's ASurfaceTransaction_setFrameRateWithChangeStrategy so the panel holds
// iOS's rate (e.g. 120 Hz) even when the picture stands still; fall back to Android 11's call.
static void set_rate(ASurfaceTransaction* t) {
  static void (*set_strategy)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t, int8_t);
  static void (*set_compat)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t);
  static int looked;
  if (!looked) {
    looked = 1;
    set_strategy = (void (*)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t, int8_t))
        dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setFrameRateWithChangeStrategy");
    set_compat = (void (*)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t))
        dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setFrameRate");
  }
  if (!g_layer || g_rate == g_rate_set) return;
  if (set_strategy) {
    set_strategy(t, g_layer->control, g_rate, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */,
                 1 /* ANATIVEWINDOW_CHANGE_FRAME_RATE_ALWAYS */);
    g_rate_set = g_rate;
  } else if (set_compat) {
    set_compat(t, g_layer->control, g_rate, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */);
    g_rate_set = g_rate;
  }
}

// Returns an errno value on failure. Sending a fence must not block SurfaceFlinger's callback.
static int send_released(int fd, uint32_t seq, int fence) {
  struct DisplayPacket p = {kDisplayReleased, seq, fence >= 0 ? kDisplayReleaseFence : 0, 0, 0};
  struct iovec iov = {&p, sizeof p};
  struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
  _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {0};
  if (fence >= 0) {
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fence, sizeof fence);
  }
  ssize_t sent;
  do sent = sendmsg(fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
  while (sent < 0 && errno == EINTR);
  if (sent < 0) return errno;
  return sent == (ssize_t)sizeof p ? 0 : EIO;
}

typedef void (*SetBufferWithRelease)(ASurfaceTransaction*, ASurfaceControl*, AHardwareBuffer*, int,
                                     void*, ASurfaceTransaction_OnBufferRelease);

static SetBufferWithRelease buffer_release_api(void) {  // g_lock held
  static SetBufferWithRelease set;
  static int looked;
  if (!looked) {
    looked = 1;
    set = (SetBufferWithRelease)dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setBufferWithRelease");
  }
  return set;
}

static void send_showing(void) {  // g_lock held
  if (g_client < 0) return;
  struct DisplayPacket p = {kDisplayShowing, g_layer != NULL, buffer_release_api() != NULL, kDisplayVersion, 0};
  ssize_t sent;
  do sent = send(g_client, &p, sizeof p, MSG_NOSIGNAL | MSG_DONTWAIT);
  while (sent < 0 && errno == EINTR);
  if (sent != (ssize_t)sizeof p) shutdown(g_client, SHUT_RDWR);
}

struct FrameRelease {
  uint32_t generation, seq;
  int forward_fence;
  int fence;
};

// The generation check also covers a worker completing after the socket has been replaced.
static int acknowledge(const struct FrameRelease* frame, int fence) {
  int error = 0;
  pthread_mutex_lock(&g_client_lock);
  if (frame->generation == g_generation && g_client >= 0) {
    error = send_released(g_client, frame->seq, fence);
    if (error && error != EAGAIN && !(fence >= 0 && error == ETOOMANYREFS))
      shutdown(g_client, SHUT_RDWR);
  }
  pthread_mutex_unlock(&g_client_lock);
  return error;
}

static void abort_release(const struct FrameRelease* frame) {
  pthread_mutex_lock(&g_client_lock);
  if (frame->generation == g_generation && g_client >= 0) shutdown(g_client, SHUT_RDWR);
  pthread_mutex_unlock(&g_client_lock);
}

static void free_release(struct FrameRelease* frame) {
  if (frame->fence >= 0) close(frame->fence);
  free(frame);
}

static void* release_after_fence(void* context) {
  struct FrameRelease* frame = context;
  int fd = -1;
  pthread_mutex_lock(&g_client_lock);
  if (frame->generation == g_generation && g_client >= 0) {
    fd = fcntl(g_client, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) shutdown(g_client, SHUT_RDWR);
  }
  pthread_mutex_unlock(&g_client_lock);
  if (fd >= 0) {
    const short closed = POLLRDHUP | POLLHUP | POLLERR | POLLNVAL;
    struct pollfd p[] = {{fd, POLLRDHUP, 0}, {frame->fence, POLLIN, 0}};
    if (frame->fence < 0) p[0].events |= POLLOUT;
    for (;;) {
      int ready;
      do ready = poll(p, 2, -1);
      while (ready < 0 && errno == EINTR);
      if (p[0].revents & closed) break;
      if (ready < 0 || (p[1].revents & (POLLERR | POLLHUP | POLLNVAL))) {
        abort_release(frame);
        break;
      }
      if (!(p[1].revents & POLLIN) && !(p[0].revents & POLLOUT)) continue;
      if (acknowledge(frame, -1) != EAGAIN) break;
      p[1].fd = -1;
      p[0].events |= POLLOUT;
    }
    close(fd);
  }
  free_release(frame);
  return NULL;
}

static void on_buffer_release(void* context, int fence) {
  struct FrameRelease* frame = context;
  if (!frame) {
    if (fence >= 0) close(fence);
    return;
  }
  frame->fence = fence;
  if (fence < 0 || frame->forward_fence) {
    int error = acknowledge(frame, fence);
    if (error != EAGAIN && !(fence >= 0 && error == ETOOMANYREFS)) {
      free_release(frame);
      return;
    }
  }
  // At most the image reader's in-flight frames can be waiting on this path.
  pthread_t worker;
  if (pthread_create(&worker, NULL, release_after_fence, frame) == 0) {
    pthread_detach(worker);
    return;
  }
  abort_release(frame);
  free_release(frame);
}

// Use the same release path for a fence collected from a transaction or a skipped frame.
static void release_frame(uint32_t generation, uint32_t seq, int fence, int forward) {
  struct FrameRelease* frame = malloc(sizeof *frame);
  if (!frame) {
    const struct FrameRelease failed = {.generation = generation};
    abort_release(&failed);
    if (fence >= 0) close(fence);
    return;
  }
  *frame = (struct FrameRelease){.generation = generation, .seq = seq, .forward_fence = forward};
  on_buffer_release(frame, fence);
}

// The app's end of a link notification: invokes a static void DisplayLink method from a
// thread of its own (this one may not be the main one).
static void tell_java(jmethodID method) {
  JNIEnv* env = NULL;
  if (!g_vm || !g_display_link || !method) return;
  if ((*g_vm)->GetEnv(g_vm, (void**)&env, JNI_VERSION_1_6) != JNI_OK) {
    if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) != JNI_OK) return;
    (*env)->CallStaticVoidMethod(env, g_display_link, method);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*g_vm)->DetachCurrentThread(g_vm);
    return;
  }
  (*env)->CallStaticVoidMethod(env, g_display_link, method);
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

// A transaction's end: the frame it replaced is off the screen once its release fence
// signals. The context is the frame replaced.
struct Shown {
  uint32_t generation;
  uint32_t replaced_seq;
  int replaced;
  struct Layer* layer;  // held
};

static void on_complete(void* context, ASurfaceTransactionStats* stats) {
  struct Shown* shown = context;
  if (shown->replaced) {
    int fence = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, shown->layer->control);
    release_frame(shown->generation, shown->replaced_seq, fence, 0);
  }
  int notify_shown = 0;
  pthread_mutex_lock(&g_lock);
  if (shown->layer == g_layer && shown->generation == g_generation && g_on_screen && !g_layer_shown) {
    g_layer_shown = 1;
    notify_shown = 1;
  }
  layer_drop(shown->layer);
  pthread_mutex_unlock(&g_lock);
  free(shown);
  if (notify_shown) tell_java(g_on_layer_shown);
}

// Two frames in one refresh followed by an empty refresh look like a stop. During a
// drag at matched high rates allow one refresh for a commit, through the flick at
// the same rate. Other flicks get half a refresh. Keep the compositor's default
// queue policy: a faster guest (144 on a 120 Hz screen) would fill a FIFO.
static pthread_mutex_t g_pace = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_committed = PTHREAD_COND_INITIALIZER;
static int64_t g_pace_end, g_wait_ns;
static int g_drag, g_matched;
static uintptr_t g_ticket, g_pending;  // late commits must not unblock a newer transaction
static void (*g_on_commit)(ASurfaceTransaction*, void*, ASurfaceTransaction_OnCommit);

static void pace(int64_t period_ns, int64_t duration_ns, int drag) {
  pthread_mutex_lock(&g_pace);
  const int64_t now = mono_ns();
  // A flick at the same rate continues the live drag, including its pending commit.
  const int lift = !drag && g_drag && now < g_pace_end && period_ns == g_wait_ns;
  const int matched = (drag && period_ns) || lift;
  const int64_t wait_ns = matched ? period_ns : period_ns / 2;
  // Each MOVE extends the drag. Keep the previous frame's ticket and the listener's
  // original deadline across those renewals. A stop or a new pace cancels the wait.
  if (!wait_ns || matched != g_matched || wait_ns != g_wait_ns || now >= g_pace_end) {
    g_pending = 0;
    pthread_cond_signal(&g_committed);
  }
  g_drag = drag && period_ns;
  g_matched = matched;
  g_wait_ns = wait_ns;
  g_pace_end = wait_ns ? now + duration_ns : 0;
  pthread_mutex_unlock(&g_pace);
}

static void on_commit(void* context, ASurfaceTransactionStats* stats) {
  (void)stats;
  pthread_mutex_lock(&g_pace);
  if (g_pending == (uintptr_t)context) {
    g_pending = 0;
    pthread_cond_signal(&g_committed);
  }
  pthread_mutex_unlock(&g_pace);
}

// Leave buffer handles and acquire fences to recvmsg. Never discard the last frame.
static int next_is_frame(int fd) {
  struct DisplayPacket next;
  return recv(fd, &next, sizeof next, MSG_PEEK | MSG_DONTWAIT) == sizeof next &&
         next.magic == kDisplayFrame;
}

// Listener only. Neither the UI nor the release callbacks need to wait for a commit.
static int superseded(int fd) {
  pthread_mutex_lock(&g_pace);
  if (!g_pace_end) {
    pthread_mutex_unlock(&g_pace);
    return 0;
  }
  const int64_t now = mono_ns();
  // At matching rates a frame that arrives during the wait is the next tick,
  // not backlog. Coalesce only frames already queued before the wait.
  const int matched = g_matched;
  const int queued = matched && next_is_frame(fd);
  if (g_pending && now < g_pace_end) {
    int64_t limit = now + g_wait_ns;
    if (limit > g_pace_end) limit = g_pace_end;
    struct timespec until = {limit / 1000000000, limit % 1000000000};
    while (g_pending) {
      if (pthread_cond_timedwait_monotonic_np(&g_committed, &g_pace, &until) != 0) {
        g_pending = 0;  // one timeout per transaction, even when draining a burst
        break;
      }
    }
  }
  if (mono_ns() >= g_pace_end) g_pace_end = 0;
  int pacing = g_pace_end != 0;
  pthread_mutex_unlock(&g_pace);
  return pacing && (matched ? queued : next_is_frame(fd));
}

// Shows or hides the layer, and how much (g_lock held, g_layer there).
static void set_shown(ASurfaceTransaction* t) {
  int visible = g_shown && g_on_screen && g_alpha > 0;
  ASurfaceTransaction_setVisibility(t, g_layer->control,
                                    visible ? ASURFACE_TRANSACTION_VISIBILITY_SHOW : ASURFACE_TRANSACTION_VISIBILITY_HIDE);
  if (visible) ASurfaceTransaction_setBufferAlpha(t, g_layer->control, g_alpha);
}

// Places the layer and shows or hides it (g_lock held). With a buffer, a frame of it.
static void apply(AHardwareBuffer* buffer, uint32_t width, uint32_t height, int fence, uint32_t seq,
                  uint32_t flags) {
  if (!g_layer) return;
  ASurfaceTransaction* t = ASurfaceTransaction_create();
  if (buffer) {
    pthread_mutex_lock(&g_pace);
    uintptr_t ticket = g_pace_end && mono_ns() < g_pace_end ? ++g_ticket : 0;
    g_pending = ticket;
    pthread_mutex_unlock(&g_pace);
    if (ticket) g_on_commit(t, (void*)ticket, on_commit);
    SetBufferWithRelease set = buffer_release_api();
    if (set) {
      struct FrameRelease* frame = malloc(sizeof *frame);
      *frame = (struct FrameRelease){.generation = g_generation, .seq = seq,
                                     .forward_fence = (flags & kDisplayReleaseFences) != 0};
      set(t, g_layer->control, buffer, fence, frame, on_buffer_release);
      if (!g_on_screen) {
        struct Shown* shown = calloc(1, sizeof *shown);
        if (shown) {
          shown->generation = g_generation;
          shown->layer = g_layer;
          ++g_layer->holds;
          ASurfaceTransaction_setOnComplete(t, shown, on_complete);
        }
      }
    } else {
      ASurfaceTransaction_setBuffer(t, g_layer->control, buffer, fence);
      struct Shown* shown = calloc(1, sizeof *shown);
      shown->generation = g_generation;
      shown->replaced = g_on_screen;
      shown->replaced_seq = g_on_screen_seq;
      shown->layer = g_layer;
      ++g_layer->holds;
      ASurfaceTransaction_setOnComplete(t, shown, on_complete);
    }
    ASurfaceTransaction_setBufferTransparency(t, g_layer->control, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
    ASurfaceTransaction_setBufferDataSpace(t, g_layer->control, ADATASPACE_SRGB);
    ARect source = {0, 0, (int32_t)width, (int32_t)height};
    ARect dest = {g_left, g_top, g_left + g_width, g_top + g_height};
    if (g_width > 0 && g_height > 0)
      ASurfaceTransaction_setGeometry(t, g_layer->control, &source, &dest, ANATIVEWINDOW_TRANSFORM_IDENTITY);
    g_on_screen = 1;
    g_on_screen_seq = seq;
    if (width != g_frame_width || height != g_frame_height) g_size_changed = 1;
    g_frame_width = width, g_frame_height = height;
  }
  set_shown(t);
  ASurfaceTransaction_setZOrder(t, g_layer->control, 1);
  set_rate(t);
  ASurfaceTransaction_apply(t);
  ASurfaceTransaction_delete(t);
}

static void forget_buffers(void) {
  for (int i = 0; i < kBuffers; ++i) {
    if (g_buffers[i].buffer) AHardwareBuffer_release(g_buffers[i].buffer);
    g_buffers[i].buffer = NULL;
  }
}

static void serve(int fd) {
  pthread_mutex_lock(&g_lock);
  pthread_mutex_lock(&g_client_lock);
  g_client = fd;
  ++g_generation;
  pthread_mutex_unlock(&g_client_lock);
  g_on_screen = 0;
  g_layer_shown = 0;
  send_showing();
  pthread_mutex_unlock(&g_lock);
  LOGI("display link: the host is here");
  for (;;) {
    struct DisplayPacket p;
    _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int) * 4)];
    struct iovec iov = {&p, sizeof p};
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    int fence = -1;
    size_t descriptors = 0;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
      int count = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
      descriptors += count;
      for (int i = 0; i < count; ++i) {
        int got;
        memcpy(&got, CMSG_DATA(c) + i * sizeof(int), sizeof got);
        if (fence < 0) fence = got; else close(got);
      }
    }
    if (n != (ssize_t)sizeof p || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
      if (fence >= 0) close(fence);
      break;
    }
    uint64_t id = (uint64_t)p.b << 32 | p.a;
    if (p.magic == kDisplayBuffer) {
      if (fence >= 0) close(fence);
      AHardwareBuffer* buffer = NULL;
      if (AHardwareBuffer_recvHandleFromUnixSocket(fd, &buffer) != 0 || !buffer) break;
      pthread_mutex_lock(&g_lock);
      int slot = -1;
      for (int i = 0; i < kBuffers; ++i)
        if (g_buffers[i].buffer && g_buffers[i].id == id) slot = i;
      for (int i = 0; slot < 0 && i < kBuffers; ++i)
        if (!g_buffers[i].buffer) slot = i;
      if (slot < 0) slot = (int)(id % kBuffers);
      if (g_buffers[slot].buffer && g_buffers[slot].id == id) {
        // The same buffer again (the host forgets what this end knows while the panel has no
        // surface): the handle held stays. Both carry the buffer's id, which SurfaceFlinger
        // caches the layer's buffers by; releasing the held one would uncache the id while the
        // new handle is sent as cached, and each frame in it would be lost ("invalid buffer id").
        AHardwareBuffer_release(buffer);
        g_buffers[slot].width = p.c, g_buffers[slot].height = p.d;
      } else {
        if (g_buffers[slot].buffer) AHardwareBuffer_release(g_buffers[slot].buffer);
        g_buffers[slot] = (struct Buffer){id, buffer, p.c, p.d};
      }
      pthread_mutex_unlock(&g_lock);
    } else if (p.magic == kDisplayFrame) {
      if (descriptors != ((p.d & kDisplayAcquireFence) != 0)) {
        if (fence >= 0) close(fence);
        break;
      }
      int skip = superseded(fd);
      int64_t t0 = mono_ns();
      pthread_mutex_lock(&g_lock);
      struct Buffer* b = NULL;
      for (int i = 0; i < kBuffers; ++i)
        if (g_buffers[i].buffer && g_buffers[i].id == id) b = &g_buffers[i];
      // The upscaler's pass (PunkVI 2.4): where it is asked for and the picture is smaller
      // than the panel, the layer shows the pass's own buffer of the panel's resolution
      // instead, drawn from this frame. The pass takes the frame's acquire fence and gives
      // the buffer its own end fence; the frame itself stays the host's, held only as long
      // as the pass reads it. A pass that answers with no buffer (off, unasked-for, or
      // failed) leaves the frame as it came, its fence with it.
      struct UpscaleResult up = {0, NULL, 0, 0, -1};
      if (b && g_layer && g_upscale && !skip && g_width > 0 && g_height > 0)
        up = upscale_frame(b->buffer, fence, b->width, b->height, g_width, g_height);
      int resized = 0;
      if (b && g_layer) ++g_frames;
      if (b && g_layer && !skip) {
        if (up.buffer) {
          apply(up.buffer, up.width, up.height, up.fence, p.c, p.d);
        } else {
          apply(b->buffer, b->width, b->height, fence, p.c, p.d);
        }
        resized = g_size_changed;
        g_size_changed = 0;
        pthread_mutex_unlock(&g_lock);
      } else {
        uint32_t generation = g_generation;
        pthread_mutex_unlock(&g_lock);
        release_frame(generation, p.c, fence, (p.d & kDisplayReleaseFences) != 0);
      }
      // ADPF, every call of it made here on the listener: it created the session, it retargets
      // the panel's rate, and it reports the work this frame took (the copy's apply, or the
      // release handed off). Android 13's updateTargetWorkDuration clears the same sample
      // vectors that reportActualWorkDuration appends to (native/android/performance_hint.cpp),
      // so a setter calling in from the panel's thread would race this one.
      int64_t want;
      pthread_mutex_lock(&g_lock);
      want = g_hint_target_ns;
      pthread_mutex_unlock(&g_lock);
      if (g_hint_session && want != g_hint_applied_ns && g_hint_update_target &&
          g_hint_update_target(g_hint_session, want) == 0)
        g_hint_applied_ns = want;
      if (g_hint_session && g_hint_report_work) {
        int64_t dt = mono_ns() - t0;
        if (dt > 0) g_hint_report_work(g_hint_session, dt);
      }
      if (resized) tell_java(g_on_frame_size);
    } else {
      if (fence >= 0) close(fence);
      break;
    }
  }
  pthread_mutex_lock(&g_lock);
  pthread_mutex_lock(&g_client_lock);
  g_client = -1;
  ++g_generation;
  // Wake workers holding a duplicate of this socket before we close the connection.
  shutdown(fd, SHUT_RDWR);
  pthread_mutex_unlock(&g_client_lock);
  pace(0, 0, 0);
  if (g_layer && g_on_screen) {
    SetBufferWithRelease set = buffer_release_api();
    if (set) {
      ASurfaceTransaction* t = ASurfaceTransaction_create();
      set(t, g_layer->control, NULL, -1, NULL, on_buffer_release);
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
    }
  }
  g_on_screen = 0;
  g_layer_shown = 0;
  // The size stays: it is the guest's panel, which a new host draws the same, and a panel laid
  // out while no frame is coming (the app coming back to the front) reads it. The next frame is
  // news either way.
  g_size_changed = 1;
  forget_buffers();
  apply(NULL, 0, 0, -1, 0, 0);  // the layer hides: what is under it shows
  pthread_mutex_unlock(&g_lock);
  close(fd);
  LOGI("display link: the host is gone");
}

// Pins the calling thread to the performance clusters (every cpufreq policy faster than
// the slowest by 10%), when there are at least four of those CPUs; a homogeneous host is
// left alone. The mask is intersected with the thread's inherited affinity.
static void pin_to_perf_cores(void) {
  struct { long khz; cpu_set_t mask; } pols[16];
  int npol = 0;
  long min_khz = 0, max_khz = 0;
  DIR* d = opendir("/sys/devices/system/cpu/cpufreq");
  if (!d) return;
  struct dirent* e;
  while ((e = readdir(d)) != NULL && npol < 16) {
    if (strncmp(e->d_name, "policy", 6) != 0) continue;
    char path[256], buf[256];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/%s/cpuinfo_max_freq", e->d_name);
    FILE* f = fopen(path, "r");
    if (!f) continue;
    long khz = 0;
    if (fscanf(f, "%ld", &khz) != 1) khz = 0;
    fclose(f);
    if (khz <= 0) continue;
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpufreq/%s/related_cpus", e->d_name);
    f = fopen(path, "r");
    if (!f) continue;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    pols[npol].khz = khz;
    CPU_ZERO(&pols[npol].mask);
    const char* p = buf;
    while (*p) {
      while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
      if (!*p) break;
      char* end = NULL;
      long a = strtol(p, &end, 10);
      if (end == p) break;
      p = end;
      long b = (*p == '-') ? strtol(p + 1, &end, 10) : a;
      if (end > p) p = end;
      for (long c = a; c <= b && c >= 0 && c < CPU_SETSIZE; ++c) CPU_SET((int)c, &pols[npol].mask);
    }
    if (CPU_COUNT(&pols[npol].mask) == 0) continue;
    if (min_khz == 0 || khz < min_khz) min_khz = khz;
    if (khz > max_khz) max_khz = khz;
    ++npol;
  }
  closedir(d);
  if (npol < 2 || max_khz <= min_khz + min_khz / 10) return;
  cpu_set_t want;
  CPU_ZERO(&want);
  for (int i = 0; i < npol; ++i)
    if (pols[i].khz > min_khz + min_khz / 20) CPU_OR(&want, &want, &pols[i].mask);
  if (CPU_COUNT(&want) < 4) return;
  cpu_set_t cur, eff;
  if (sched_getaffinity(0, sizeof cur, &cur) != 0) return;
  CPU_AND(&eff, &want, &cur);
  if (CPU_COUNT(&eff) > 0) sched_setaffinity(0, sizeof eff, &eff);
}

static void* listen_main(void* arg) {
  (void)arg;
  setpriority(PRIO_PROCESS, 0, -8);
  pin_to_perf_cores();
  pthread_mutex_lock(&g_lock);
  hint_init_for_tid((int32_t)syscall(SYS_gettid));
  pthread_mutex_unlock(&g_lock);
  struct sockaddr_un sa = {0};
  sa.sun_family = AF_UNIX;
  const size_t n = strlen(IDROID_DISPLAY_LINK_NAME);
  memcpy(sa.sun_path + 1, IDROID_DISPLAY_LINK_NAME, n);
  int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (ls < 0 || bind(ls, (struct sockaddr*)&sa, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n)) != 0 ||
      listen(ls, 1) != 0) {
    LOGI("display link: cannot listen: %s", strerror(errno));
    if (ls >= 0) close(ls);
    return NULL;
  }
  for (;;) {
    int fd = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    serve(fd);
  }
  close(ls);
  return NULL;
}

// The surface the layer lies on (null: none), from the panel's view.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setSurface(JNIEnv* env, jclass cls, jobject surface,
                                                                   jobject parent) {
  if (g_vm == NULL) (*env)->GetJavaVM(env, &g_vm);
  if (g_display_link == NULL) g_display_link = (jclass)(*env)->NewGlobalRef(env, cls);
  if (g_on_frame_size == NULL) {
    g_on_frame_size = (*env)->GetStaticMethodID(env, cls, "onFrameSize", "()V");
    if (g_on_frame_size == NULL) (*env)->ExceptionClear(env);  // no such method: the panel stays as it is
  }
  if (g_on_layer_shown == NULL) {
    g_on_layer_shown = (*env)->GetStaticMethodID(env, cls, "onLayerShown", "()V");
    if (g_on_layer_shown == NULL) (*env)->ExceptionClear(env);
  }
  pthread_mutex_lock(&g_lock);
  // The parent the layer lies on: the view's own control (Android 14's bridge from
  // SurfaceView.getSurfaceControl()), else a host layer of ours on the window.
  ANativeWindow* new_window = NULL;
  ASurfaceControl* new_parent = NULL;
  int new_owned = 0;
  if (surface) {
    if (parent) {
      ASurfaceControl* (*from_java)(JNIEnv*, jobject) = dlsym(RTLD_DEFAULT, "ASurfaceControl_fromJava");
      if (from_java) new_parent = from_java(env, parent);
    }
    if (!new_parent) {
      new_window = ANativeWindow_fromSurface(env, surface);
      if (new_window) new_parent = ASurfaceControl_createFromWindow(new_window, "iDroid panel host");
      if (new_parent) new_owned = 1;
      else if (new_window) { ANativeWindow_release(new_window); new_window = NULL; }
    }
  }
  if (g_layer && new_parent) {
    // Move the live buffer-bearing layer onto the new output parent atomically so an
    // active or idle frame keeps its buffer ownership and fences across display switches.
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    if (new_owned) {
      ASurfaceTransaction_setVisibility(t, new_parent, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
      ASurfaceTransaction_setZOrder(t, new_parent, 1);
    }
    ASurfaceTransaction_reparent(t, g_layer->control, new_parent);
    if (g_parent && g_parent_owned) ASurfaceTransaction_reparent(t, g_parent, NULL);
    g_rate_set = 0;  // a new display surface may target a different refresh rate
    set_shown(t);
    set_rate(t);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
    if (g_parent) ASurfaceControl_release(g_parent);
    if (g_window) ANativeWindow_release(g_window);
    g_parent = new_parent;
    g_window = new_window;
    g_parent_owned = new_owned;
  } else {
    if (g_layer) {
      ASurfaceTransaction* t = ASurfaceTransaction_create();
      SetBufferWithRelease set = buffer_release_api();
      if (set && g_on_screen) set(t, g_layer->control, NULL, -1, NULL, on_buffer_release);
      ASurfaceTransaction_reparent(t, g_layer->control, NULL);
      if (g_parent && g_parent_owned) ASurfaceTransaction_reparent(t, g_parent, NULL);
      if (!set && g_on_screen && g_client >= 0) {
        // Removing the layer is the transaction that releases its last buffer.
        struct Shown* shown = malloc(sizeof *shown);
        *shown = (struct Shown){g_generation, g_on_screen_seq, 1, g_layer};
        ++g_layer->holds;
        ASurfaceTransaction_setOnComplete(t, shown, on_complete);
      }
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
      layer_drop(g_layer);
      g_layer = NULL;
    } else if (g_parent && g_parent_owned) {
      ASurfaceTransaction* t = ASurfaceTransaction_create();
      ASurfaceTransaction_reparent(t, g_parent, NULL);
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
    }
    if (g_parent) {
      ASurfaceControl_release(g_parent);
      g_parent = NULL;
    }
    if (g_window) {
      ANativeWindow_release(g_window);
      g_window = NULL;
    }
    g_parent_owned = 0;
    g_on_screen = 0;
    g_layer_shown = 0;
    if (new_parent) {
      ASurfaceControl* control = ASurfaceControl_create(new_parent, "iDroid panel");
      if (control) {
        g_layer = calloc(1, sizeof *g_layer);
        g_layer->control = control;
        g_layer->holds = 1;
        g_parent = new_parent;
        g_window = new_window;
        g_parent_owned = new_owned;
        if (new_owned) {
          ASurfaceTransaction* t = ASurfaceTransaction_create();
          ASurfaceTransaction_setVisibility(t, g_parent, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
          ASurfaceTransaction_setZOrder(t, g_parent, 1);
          ASurfaceTransaction_apply(t);
          ASurfaceTransaction_delete(t);
        }
      } else {
        ASurfaceControl_release(new_parent);
        if (new_window) ANativeWindow_release(new_window);
      }
    } else if (new_window) {
      ANativeWindow_release(new_window);
    }
    g_rate_set = 0;  // a new layer has no rate yet
  }
  pace(0, 0, 0);
  send_showing();
  if (!g_started) {
    g_on_commit = dlsym(RTLD_DEFAULT, "ASurfaceTransaction_setOnCommit");
    g_started = 1;
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &attr, listen_main, NULL);
    pthread_attr_destroy(&attr);
  }
  pthread_mutex_unlock(&g_lock);
}

JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setPacing(JNIEnv* env, jclass cls, jlong period_ns,
                                                                   jlong duration_ns, jboolean drag) {
  (void)env;
  (void)cls;
  if (g_on_commit) pace(period_ns, duration_ns, drag);
}

// How many pictures a second the host sends at most.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setFrameRate(JNIEnv* env, jclass cls, jfloat hz) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  g_rate = hz;
  // Only recorded here: the listener applies a changed target before the next frame it
  // reports (g_hint_applied_ns), so the session's calls stay on that one thread.
  if (hz > 10.0f) g_hint_target_ns = (int64_t)(1000000000.0 / hz);
  if (g_layer && g_rate != g_rate_set) {
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    set_rate(t);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
  }
  pthread_mutex_unlock(&g_lock);
}

// The panel's rectangle on the surface, in its pixels, and whether the panel is on.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setPanel(JNIEnv* env, jclass cls, jint left, jint top,
                                                                   jint width, jint height, jboolean on) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  g_left = left, g_top = top, g_width = width, g_height = height;
  g_shown = on;
  if (!on) pace(0, 0, 0);
  if (g_layer) {
    ASurfaceTransaction* t = ASurfaceTransaction_create();
    if (g_on_screen && g_width > 0 && g_height > 0) {
      ARect source = {0, 0, (int32_t)g_frame_width, (int32_t)g_frame_height};
      ARect dest = {g_left, g_top, g_left + g_width, g_top + g_height};
      ASurfaceTransaction_setGeometry(t, g_layer->control, &source, &dest, ANATIVEWINDOW_TRANSFORM_IDENTITY);
    }
    set_shown(t);
    ASurfaceTransaction_apply(t);
    ASurfaceTransaction_delete(t);
  }
  pthread_mutex_unlock(&g_lock);
}

// How much the layer shows, from 0 (hidden) to 1: the panel fades in over the boot animation.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setAlpha(JNIEnv* env, jclass cls, jfloat alpha) {
  (void)env;
  (void)cls;
  if (alpha < 0) alpha = 0;
  if (alpha > 1) alpha = 1;
  pthread_mutex_lock(&g_lock);
  if (alpha != g_alpha) {
    g_alpha = alpha;
    if (g_layer) {
      ASurfaceTransaction* t = ASurfaceTransaction_create();
      set_shown(t);
      ASurfaceTransaction_apply(t);
      ASurfaceTransaction_delete(t);
    }
  }
  pthread_mutex_unlock(&g_lock);
}

// PunkVI 2.4's upscaler: whether the panel's frames are drawn into the panel's own
// resolution by the FSR1 pass before they reach the layer. Off by default; the panel says
// at each layout, and the pass's sizes come with the frames themselves.
JNIEXPORT void JNICALL Java_dev_idroid_panel_DisplayLink_setUpscale(JNIEnv* env, jclass cls,
                                                                   jboolean on) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  g_upscale = on;
  pthread_mutex_unlock(&g_lock);
  LOGI("display link: the FSR1 upscaler is %s", on ? "on" : "off");
}

// How many frames the host has sent: the panel tells from them when iOS's screen moves.
JNIEXPORT jlong JNICALL Java_dev_idroid_panel_DisplayLink_frameCount(JNIEnv* env, jclass cls) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  int64_t n = g_frames;
  pthread_mutex_unlock(&g_lock);
  return n;
}

// The size of the picture the host's frames carry, as the last one said it, in one read: width
// in the high half, height in the low, and 0 where none has come. Under hardware rendering no
// frame reaches PanelView's bitmap, so this is what its layout reads the panel's shape from.
JNIEXPORT jlong JNICALL Java_dev_idroid_panel_DisplayLink_frameSizeNative(JNIEnv* env, jclass cls) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  jlong size = (jlong)g_frame_width << 32 | (jlong)g_frame_height;
  pthread_mutex_unlock(&g_lock);
  return size;
}

// Whether the layer's first transaction has completed on SurfaceFlinger.
JNIEXPORT jboolean JNICALL Java_dev_idroid_panel_DisplayLink_onScreenNative(JNIEnv* env, jclass cls) {
  (void)env;
  (void)cls;
  pthread_mutex_lock(&g_lock);
  jboolean shown = g_layer_shown ? JNI_TRUE : JNI_FALSE;
  pthread_mutex_unlock(&g_lock);
  return shown;
}
