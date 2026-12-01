#ifndef GW_LANBRIDGE_KERNEL_H
#define GW_LANBRIDGE_KERNEL_H
#include "lanbridge_config.h"
enum { LBK_SCAN, LBK_UP, LBK_DOWN };
typedef struct {
    int active, wireguard, vxlan, bridge, error;
    unsigned wg_index, vx_index, bridge_index;
    long long handshake;
    unsigned long long received, sent;
} lb_kernel_status;
int lb_kernel_init(const char *root);
void lb_kernel_close(void); /* keeps established kernel interfaces */
int lb_kernel_begin(int action, const lb_config *config, int configured);
int lb_kernel_step(void); /* 0 pending, 1 completed, -1 failed; always nonblocking */
const lb_kernel_status *lb_kernel_snapshot(void);
int lb_kernel_busy(void);
#endif
