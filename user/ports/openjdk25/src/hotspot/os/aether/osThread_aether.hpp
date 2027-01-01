// SPDX-License-Identifier: GPL-2.0-only

#ifndef OS_AETHER_OSTHREAD_AETHER_HPP
#define OS_AETHER_OSTHREAD_AETHER_HPP

#include "aetherParkPermit.hpp"
#include "runtime/osThreadBase.hpp"
#include "utilities/globalDefinitions.hpp"

extern "C" {
#include <aether/interrupt.h>
}

class OSThread : public OSThreadBase {
    friend class os;
    friend class VMStructs;

    uint64_t _id;
    aether_handle_t _handle;
    char *_stack;
    const size_t _stack_size;
    unsigned int _references = 1;
    AetherParkPermit _ready;
    AetherParkPermit _start;
    bool _setup_ok = false;
    bool _started = false;
    bool _cancel = false;
    OSThread *_next_retired = nullptr;
    aether_interrupt_gate _interrupt_gate{};
    char *_fault_stack = nullptr;
    size_t _fault_stack_size = 0;

  public:
    OSThread(uint64_t id, aether_handle_t handle, char *stack = nullptr,
             size_t stack_size = 0)
        : _id(id), _handle(handle), _stack(stack), _stack_size(stack_size) {}
    ~OSThread();

    static void enter(uint64_t thread_pointer);
    static void reap(uint64_t argument);
    void retain();
    void release();

    aether_handle_t handle() const { return _handle; }
    uint64_t thread_id() const { return _id; }
    aether_interrupt_gate *interrupt_gate() { return &_interrupt_gate; }
    bool install_fault_handler(size_t stack_size);
    void remove_fault_handler();
    uintx thread_id_for_printing() const override {
        return static_cast<uintx>(_id);
    }
};

#endif // OS_AETHER_OSTHREAD_AETHER_HPP
