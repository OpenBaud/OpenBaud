#ifndef GW_BOARD_IO_H
#define GW_BOARD_IO_H
#include "gw.h"

/* Fixed panel channels, in DI1, DI2, DO1, DO2 order. -1 denotes no reading. */
extern const char *const board_io_keys[4];
/* A nonnegative state is the original level awaiting a matching readback. */
enum { BOARD_READY = -1, BOARD_TESTING = -2 };
int board_io_read(int levels[4], int states[4]);
enum board_write_result {
    BOARD_WRITE_OK, BOARD_WRITE_BUSY, BOARD_WRITE_UNAVAILABLE, BOARD_WRITE_OPEN_FAILED, BOARD_WRITE_UNCERTAIN
};
enum board_write_result board_io_write(int index, int level);
int board_io_probe_run(const char *port, int expected, cJSON **reply);
cJSON *board_io_snapshot(void);
#endif
