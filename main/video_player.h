#pragma once
#include <stdbool.h>

/* The /videos list and playback. False only if the panel failed. *idle is set when the list or a
 * paused video sat for the SLEEP time with no input, so the board should go to sleep. */
bool video_player_select(bool *idle);
