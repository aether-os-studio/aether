static int value;

__attribute__((constructor)) static void init(void) { value = 25; }

int native_link_dependency(void) { return value; }
