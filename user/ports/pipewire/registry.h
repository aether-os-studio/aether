#pragma once
#include <pipewire/impl-module.h>
#include <spa/support/plugin.h>
pw_impl_module_init_func_t aether_module_init(const char *name);
spa_handle_factory_enum_func_t aether_spa_enum(const char *lib);
