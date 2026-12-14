#ifndef P4IO_DM_CAPTURE_COM_H
#define P4IO_DM_CAPTURE_COM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "p4io-dm-capture/transport.h"

#define COM_MAX_PORTS 32

struct com_port_info {
    char name[16]; /* "COM3" */
    char device[96]; /* "\Device\Serial0", "\Device\VCP0", ... */
};

/* List serial ports from HKLM\HARDWARE\DEVICEMAP\SERIALCOMM. */
size_t com_enumerate(struct com_port_info *out, size_t max);

/* Open a COM port as a raw 8N1 transport. NULL if it cannot be opened (in
   use, missing, ...). */
struct transport *com_transport_open(const char *name, uint32_t baud);

#endif
