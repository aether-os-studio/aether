#include <kernel/address_space.h>
#include <kernel/cpu.h>

bool address_space_activate(struct address_space *space) {
    struct cpu *cpu = arch_cpu_current();
    /* Kernel interrupts cannot switch the address space beneath this call. */
    if (space == cpu->address_space)
        return true;
    uint64_t flags = arch_irq_save();
    if (space != NULL && !resource_get(address_space_resource(space))) {
        arch_irq_restore(flags);
        return false;
    }
    struct address_space *previous = cpu->address_space;
    arch_user_switch(space != NULL ? address_space_root(space) : NULL,
                     space != NULL ? address_space_asid(space) : 0);
    cpu->address_space = space;
    if (previous != NULL)
        resource_put(address_space_resource(previous));
    arch_irq_restore(flags);
    return true;
}
