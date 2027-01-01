// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_VMSTRUCTS_AETHER_HPP
#define OS_AETHER_VMSTRUCTS_AETHER_HPP

#define VM_STRUCTS_OS(nonstatic_field, static_field,                           \
                      unchecked_nonstatic_field, volatile_nonstatic_field,     \
                      nonproduct_nonstatic_field)                              \
    nonstatic_field(OSThread, _id, uint64_t)

#define VM_TYPES_OS(declare_type, declare_toplevel_type, declare_oop_type,     \
                    declare_integer_type, declare_unsigned_integer_type)

#define VM_INT_CONSTANTS_OS(declare_constant, declare_preprocessor_constant)
#define VM_LONG_CONSTANTS_OS(declare_constant, declare_preprocessor_constant)
#define VM_ADDRESSES_OS(declare_address, declare_preprocessor_address,         \
                        declare_function)

#endif // OS_AETHER_VMSTRUCTS_AETHER_HPP
