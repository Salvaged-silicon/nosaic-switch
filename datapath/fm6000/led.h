/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_FM6000_LED_H
#define NOSAIC_FM6000_LED_H

/* Front-panel port LEDs on the SCD (led.c). */
int fm_led_open(void);
/* Set every lamp from link_up(port) (1 = up): green or dark. Returns how
 * many are lit, or -1 if the SCD is not mapped. */
int fm_led_poll(int (*link_up)(int port));
void fm_led_close(void);

#endif
