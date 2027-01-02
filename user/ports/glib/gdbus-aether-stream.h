#pragma once

#include "giostream.h"

GIOStream *_g_dbus_aether_stream_connect(const gchar *name,
                                         GCancellable *cancellable,
                                         GError **error);
gboolean _g_dbus_aether_stream_is_native(GIOStream *stream);
