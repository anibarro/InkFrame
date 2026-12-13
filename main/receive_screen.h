#pragma once
#include <stdbool.h>
#include <stddef.h>

/* The RECEIVE screen under PHOTOS: Wi-Fi and Quick Share run while it is open. Leaves on BOOT, PWR, a long
 * touch, a swipe right, the BACK button, or after five idle minutes. last_saved gets the name of the last
 * photo received (empty if none). False if the panel failed. */
bool receive_screen(char *last_saved, size_t size);
