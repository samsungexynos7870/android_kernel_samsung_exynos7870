/*
 * Broadcom BCM43xx combo-chip FM radio support.
 *
 * The FM tuner is controlled through HCI vendor commands on the shared
 * Bluetooth UART. The Samsung serial driver exports a claimed, polled raw
 * mode for this driver, and the bcm43xx Bluetooth driver exports the chip
 * power sequencing.
 */
#ifndef _LINUX_BCM43XX_FM_H
#define _LINUX_BCM43XX_FM_H

#include <linux/types.h>

struct uart_port;

/* Bluetooth chip power control (drivers/bluetooth/bcm43xx.c) */
bool bcm43xx_bt_is_enabled(void);
int bcm43xx_fm_power_cycle(void);
void bcm43xx_fm_power_off(void);

/* Claimed raw UART access (drivers/tty/serial/samsung.c) */
struct uart_port *s3c24xx_serial_fm_claim(unsigned int line);
void s3c24xx_serial_fm_release(struct uart_port *port);
int s3c24xx_serial_fm_write(struct uart_port *port, const u8 *buf,
			    int len, int timeout_ms);
int s3c24xx_serial_fm_read(struct uart_port *port, u8 *buf,
			   int len, int timeout_ms);

#endif /* _LINUX_BCM43XX_FM_H */
