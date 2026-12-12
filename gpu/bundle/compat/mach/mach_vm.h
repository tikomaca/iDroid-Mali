// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later

// The iOS SDK's <mach/mach_vm.h> is one #error line; libsystem_kernel exports the calls all the
// same. The ones the bundle makes, declared as XNU's mach_vm.defs gives them.
#ifndef IDROID_COMPAT_MACH_VM_H_
#define IDROID_COMPAT_MACH_VM_H_

#include <mach/mach.h>
#include <mach/vm_region.h>
#include <sys/cdefs.h>

__BEGIN_DECLS
kern_return_t mach_vm_allocate(vm_map_t target, mach_vm_address_t *address, mach_vm_size_t size,
                               int flags);
kern_return_t mach_vm_deallocate(vm_map_t target, mach_vm_address_t address, mach_vm_size_t size);
kern_return_t mach_vm_region(vm_map_read_t target, mach_vm_address_t *address,
                             mach_vm_size_t *size, vm_region_flavor_t flavor,
                             vm_region_info_t info, mach_msg_type_number_t *count,
                             mach_port_t *object_name);
kern_return_t mach_vm_region_recurse(vm_map_read_t target, mach_vm_address_t *address,
                                     mach_vm_size_t *size, natural_t *depth,
                                     vm_region_recurse_info_t info,
                                     mach_msg_type_number_t *count);
kern_return_t mach_vm_remap(vm_map_t target, mach_vm_address_t *address, mach_vm_size_t size,
                            mach_vm_offset_t mask, int flags, vm_map_t source,
                            mach_vm_address_t source_address, boolean_t copy,
                            vm_prot_t *current, vm_prot_t *maximum, vm_inherit_t inheritance);
kern_return_t mach_vm_page_range_query(vm_map_read_t target, mach_vm_offset_t address,
                                       mach_vm_size_t size, mach_vm_address_t dispositions,
                                       mach_vm_size_t *count);
kern_return_t mach_vm_page_info(vm_map_read_t target, mach_vm_address_t address,
                                vm_page_info_flavor_t flavor, vm_page_info_t info,
                                mach_msg_type_number_t *count);
__END_DECLS

#endif
