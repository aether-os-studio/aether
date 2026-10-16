abi-variants := ilp32 ilp32d lp64 lp64d

abi-ilp32-condition := __WORDSIZE == 32 && defined __riscv_float_abi_soft
abi-ilp32d-condition := __WORDSIZE == 32 && defined __riscv_float_abi_double
abi-lp64-condition := __WORDSIZE == 64 && defined __riscv_float_abi_soft
abi-lp64d-condition := __WORDSIZE == 64 && defined __riscv_float_abi_double

ifeq ($(subdir),string)
# The machine's static startup redirects these away from IFUNC resolvers.
sysdep_routines += memcmp-generic memcpy-generic memmove-generic \
                   memset-generic strlen-generic
endif

ifeq ($(subdir),misc)
sysdep_headers += sys/hwprobe.h sys/cachectl.h
sysdep_routines += linux-gateway hwprobe flush-icache
endif
