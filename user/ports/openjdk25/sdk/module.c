extern void __cxa_finalize(void *module);

__attribute__((visibility("hidden"))) void *const __dso_handle =
    (void *)&__dso_handle;

__attribute__((destructor)) static void finalize(void) {
    __cxa_finalize((void *)&__dso_handle);
}
