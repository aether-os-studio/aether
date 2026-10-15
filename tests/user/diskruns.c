/* The program the disk filesystem check ends by running. */

#include <aether/syscall.h>
#include <string.h>

int main(void) {
    const char message[] =
        "diskfs: a program held on the disk was loaded and ran";
    (void)aether_log_print(AETHER_LOG_INFO, message, sizeof(message) - 1);
    return 0;
}
