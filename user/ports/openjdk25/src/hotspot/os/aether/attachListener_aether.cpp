// SPDX-License-Identifier: GPL-2.0-only

#include "services/attachListener.hpp"

#if INCLUDE_SERVICES
// Attaching requires an Aether capability transport and a corresponding JDK
// attach provider. In-process management stays independent of this service.
void AttachListener::vm_start() {}
void AttachListener::abort() {}
bool AttachListener::init_at_startup() { return false; }
bool AttachListener::is_init_trigger() { return false; }
bool AttachListener::check_socket_file() { return false; }
int AttachListener::pd_init() { return -1; }
void AttachListener::pd_detachall() {}
void AttachListener::pd_data_dump() {}
AttachOperation *AttachListener::dequeue() { return nullptr; }
#endif
