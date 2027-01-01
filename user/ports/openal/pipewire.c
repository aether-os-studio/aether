#include "config.h"
#include <stdlib.h>
#include "alMain.h"
#include "alu.h"
#include "threads.h"
#include "compat.h"
#include "backends/base.h"
#include "audio.h"

typedef struct ALCaetherBackend {
    DERIVE_FROM_TYPE(ALCbackend);
    struct media_audio audio;
    althrd_t mixer;
    void *samples;
    size_t bytes;
} ALCaetherBackend;

static const char deviceName[] = "PipeWire";

static void ALCaetherBackend_stop(ALCaetherBackend *self);
static void ALCaetherBackend_Destruct(ALCaetherBackend *self) {
    ALCaetherBackend_stop(self);
    ALCbackend_Destruct(STATIC_CAST(ALCbackend, self));
}

static ALCenum ALCaetherBackend_open(ALCaetherBackend *self,
                                     const ALCchar *name) {
    if (name && strcmp(name, deviceName))
        return ALC_INVALID_VALUE;
    if (media_audio_open(&self->audio))
        return ALC_INVALID_DEVICE;
    if (!(self->audio.directions & PW_PCM_OUTPUT)) {
        media_audio_close(&self->audio);
        return ALC_INVALID_DEVICE;
    }
    ALCdevice *device = STATIC_CAST(ALCbackend, self)->mDevice;
    alstr_copy_cstr(&device->DeviceName, deviceName);
    return ALC_NO_ERROR;
}

static ALCboolean ALCaetherBackend_reset(ALCaetherBackend *self) {
    struct media_audio *audio = &self->audio;
    if (!audio->session.channel && media_audio_open(audio))
        return ALC_FALSE;
    ALCdevice *device = STATIC_CAST(ALCbackend, self)->mDevice;
    device->Frequency = audio->rate;
    device->FmtChans = audio->channels == 1 ? DevFmtMono : DevFmtStereo;
    device->FmtType = DevFmtFloat;
    device->UpdateSize = audio->frames;
    device->NumUpdates = audio->periods;
    SetDefaultWFXChannelOrder(device);
    return ALC_TRUE;
}

// clang-format off
static DECLARE_FORWARD2(ALCaetherBackend, ALCbackend, ALCenum, captureSamples, void *, ALCuint)
static DECLARE_FORWARD(ALCaetherBackend, ALCbackend, ALCuint, availableSamples)
static DECLARE_FORWARD(ALCaetherBackend, ALCbackend, ClockLatency, getClockLatency)
static DECLARE_FORWARD(ALCaetherBackend, ALCbackend, void, lock)
static DECLARE_FORWARD(ALCaetherBackend, ALCbackend, void, unlock)
DECLARE_DEFAULT_ALLOCATORS(ALCaetherBackend)
    // clang-format on

    static int mixer(void *data) {
    ALCaetherBackend *self = data;
    ALCdevice *device = STATIC_CAST(ALCbackend, self)->mDevice;
    while (ATOMIC_LOAD(&device->Connected, almemory_order_acquire)) {
        ALCaetherBackend_lock(self);
        aluMixData(device, self->samples, device->UpdateSize);
        ALCaetherBackend_unlock(self);
        int status =
            media_audio_transfer(&self->audio, self->samples, self->bytes);
        if (status) {
            if (status != AETHER_INTERRUPTED)
                aluHandleDisconnect(device, "PipeWire stream failed (%d)",
                                    status);
            break;
        }
    }
    return 0;
}

static ALCboolean ALCaetherBackend_start(ALCaetherBackend *self) {
    ALCdevice *device = STATIC_CAST(ALCbackend, self)->mDevice;
    if (self->mixer)
        return ALC_TRUE;
    if (!self->audio.session.channel && media_audio_open(&self->audio))
        return ALC_FALSE;
    size_t channels = ChannelsFromDevFmt(device->FmtChans, device->AmbiOrder);
    size_t frames;
    if (__builtin_mul_overflow((size_t)device->UpdateSize, device->NumUpdates,
                               &frames) ||
        __builtin_mul_overflow((size_t)device->UpdateSize,
                               channels * sizeof(float), &self->bytes))
        goto fail;
    if (media_audio_configure(&self->audio, false, PW_PCM_F32,
                              device->Frequency, channels, frames))
        goto fail;
    self->samples = malloc(self->bytes);
    if (!self->samples ||
        althrd_create(&self->mixer, mixer, self) != althrd_success)
        goto fail;
    return ALC_TRUE;
fail:
    ALCaetherBackend_stop(self);
    return ALC_FALSE;
}

static void ALCaetherBackend_stop(ALCaetherBackend *self) {
    if (self->mixer) {
        media_audio_stop(&self->audio);
        althrd_join(self->mixer, NULL);
        self->mixer = NULL;
    }
    free(self->samples);
    self->samples = NULL;
    media_audio_close(&self->audio);
}

DEFINE_ALCBACKEND_VTABLE(ALCaetherBackend);

static void ALCaetherBackend_Construct(ALCaetherBackend *self,
                                       ALCdevice *device) {
    ALCbackend_Construct(STATIC_CAST(ALCbackend, self), device);
    SET_VTABLE2(ALCaetherBackend, ALCbackend, self);
    self->mixer = NULL;
    self->samples = NULL;
    self->audio = (struct media_audio){0};
}

typedef struct ALCaetherBackendFactory {
    DERIVE_FROM_TYPE(ALCbackendFactory);
} ALCaetherBackendFactory;

static ALCboolean ALCaetherBackendFactory_init(ALCaetherBackendFactory *self) {
    return ALC_TRUE;
}
// clang-format off
static DECLARE_FORWARD(ALCaetherBackendFactory, ALCbackendFactory, void, deinit)
    // clang-format on

    static ALCboolean
    ALCaetherBackendFactory_querySupport(ALCaetherBackendFactory *self,
                                         ALCbackend_Type type) {
    return type == ALCbackend_Playback;
}

static void ALCaetherBackendFactory_probe(ALCaetherBackendFactory *self,
                                          enum DevProbe type, al_string *out) {
    struct media_audio audio;
    if (type == ALL_DEVICE_PROBE && !media_audio_open(&audio)) {
        if (audio.directions & PW_PCM_OUTPUT)
            alstr_append_range(out, deviceName,
                               deviceName + sizeof(deviceName));
        media_audio_close(&audio);
    }
}

static ALCbackend *
ALCaetherBackendFactory_createBackend(ALCaetherBackendFactory *self,
                                      ALCdevice *device, ALCbackend_Type type) {
    if (type != ALCbackend_Playback)
        return NULL;
    ALCaetherBackend *backend;
    NEW_OBJ(backend, ALCaetherBackend)(device);
    return backend ? STATIC_CAST(ALCbackend, backend) : NULL;
}

DEFINE_ALCBACKENDFACTORY_VTABLE(ALCaetherBackendFactory);

ALCbackendFactory *ALCaetherBackendFactory_getFactory(void) {
    static ALCaetherBackendFactory factory = {
        {GET_VTABLE2(ALCaetherBackendFactory, ALCbackendFactory)}};
    return STATIC_CAST(ALCbackendFactory, &factory);
}
