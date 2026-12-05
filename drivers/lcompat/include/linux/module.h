#pragma once

/* Built-in module parameters retain the defaults in the driver source. */
#define THIS_MODULE NULL
#define __MODULE_STRING(x) #x
#define module_param(name, type, permissions)
#define MODULE_PARM_DESC(name, description)
#define MODULE_DEVICE_TABLE(bus, ids)
#define MODULE_AUTHOR(author)
#define MODULE_DESCRIPTION(description)
#define MODULE_LICENSE(license)
