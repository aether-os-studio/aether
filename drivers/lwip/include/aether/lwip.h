#ifndef AETHER_LWIP_H
#define AETHER_LWIP_H
/* Initialize the event-loop stack and its secret ISN key. Needs kernel entropy.
 */
int aether_lwip_init(void);
#endif
