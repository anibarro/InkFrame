#pragma once

/* The battery voltage, through the board's 1:2 divider on GPIO 4 (ADC1 channel 3). Millivolts, or -1 if the
 * reading failed. */
int battery_millivolts(void);
/* A rough charge, 0..100, from a lithium cell's voltage. */
int battery_percent_of(int millivolts);
/* battery_percent_of the measured voltage, or -1 if it could not be measured. */
int battery_percent(void);
