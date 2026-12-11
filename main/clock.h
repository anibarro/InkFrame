#pragma once
#include <stdbool.h>
#include <time.h>

/* The board's PCF85063 clock chip (I2C 0x51, on the shared bus), which keeps the time with the battery
 * connected. The time is a plain wall-clock time: there are no time zones or daylight saving here. */

/* Reads the chip into the system clock. Call once after board_init. */
void clock_init(void);
/* The current time; false if the clock was never set or lost its time. */
bool clock_get(struct tm *now);
/* Sets the chip and the system clock. False if the chip did not answer. */
bool clock_set(const struct tm *when);
/* Days in a month (month 1..12), leap years included. */
int clock_days_in_month(int year, int month);
