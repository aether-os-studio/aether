#ifndef TEST_NVIDIA_NV_REG_H
#define TEST_NVIDIA_NV_REG_H
#ifdef NV_DEFINE_REGISTRY_KEY_TABLE
static NvU32 registry_defaults[] = {UINT32_MAX, 1, 0};
nv_parm_t nv_parms[] = {{"ResmanDebugLevel", &registry_defaults[0]},
                        {"EnableMSI", &registry_defaults[1]},
                        {"EnableS0ixPowerManagement", &registry_defaults[2]},
                        {NULL, NULL}};
#else
extern nv_parm_t nv_parms[];
#endif
#endif
