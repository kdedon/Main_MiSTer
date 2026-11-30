#ifndef GENERIC_NET_H
#define GENERIC_NET_H

// Frame ring at DDR3 0x30400000 that any core can declare (docs/generic-net.md).
void generic_net_poll(void);
void generic_net_stop(void);

#endif
