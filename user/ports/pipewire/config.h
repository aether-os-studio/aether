#pragma once
#define GETTEXT_PACKAGE "pipewire"
#define PLUGINDIR "/usr/lib/spa-0.2"
#define PIPEWIRE_CONFIG_DIR "/usr/share/pipewire"
#define PIPEWIRE_CONFDATADIR "/usr/share/pipewire"
#define PIPEWIRE_CONFDIR "/etc/pipewire"
#define PACKAGE_NAME "PipeWire"
#define HAVE_PWD_H 1
#include <aether/types.h>
#define PATH_MAX AETHER_PAGE_SIZE
#define PACKAGE_VERSION pw_get_headers_version()
