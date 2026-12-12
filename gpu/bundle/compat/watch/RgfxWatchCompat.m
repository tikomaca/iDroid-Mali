// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later

// What the bundle takes from iOS's Metal that watchOS's does not export: the error domains of
// Metal's file I/O and of its tensors, neither of which a watch has. The bundle names them
// only in the errors of calls it does not support, so its own strings stand in; the watch's
// bundle is linked with this file, and the linker takes these definitions before the
// framework's (scripts/build-gpu.sh).
#import <Foundation/Foundation.h>

NSErrorDomain const MTLIOErrorDomain = @"MTLIOError";
NSErrorDomain const MTLTensorDomain = @"MTLTensorDomain";
