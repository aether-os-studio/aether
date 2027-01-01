#ifndef AETHER_PIPEWIRE_PCM_H
#define AETHER_PIPEWIRE_PCM_H

#include <aether/libdevice.h>

#define PW_PCM_SERVICE "session/audio/pipewire"
#define PW_PCM_VERSION UINT32_C(0x50430001)

enum pw_pcm_method {
    PW_PCM_INFO = DEVICE_FIRST_METHOD, /* rate, channels, period frames,
                                          periods, directions */
    PW_PCM_CONFIGURE,                  /* rate, channels, format */
    PW_PCM_STATUS                      /* frames transferred, frames lost */
};

enum pw_pcm_format { PW_PCM_S16 = 1, PW_PCM_F32 };
enum pw_pcm_direction { PW_PCM_OUTPUT = 1, PW_PCM_INPUT = 2 };

#endif
