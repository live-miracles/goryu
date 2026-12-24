#ifndef FAKE_CLOCK_H
#define FAKE_CLOCK_H

/* runtime.c's clocks, sleep and run flag, scripted. Time moves only when a test (or
 * sleep_ms) moves it. It defines functions, so a test includes it in its one .c file. */

#include "../../src/runtime.h"

static long long g_now;
static long long g_wall_offset = 1700000000000LL; /* wall_ms() - now_ms() */
static int g_running = 1;
static int g_sleeps;
/* Called after each sleep_ms(), so a test can play the other threads. */
static void (*g_on_sleep)(void);

long long now_ms(void) {
    return g_now;
}
long long wall_ms(void) {
    return g_now + g_wall_offset;
}
int relay_running(void) {
    return g_running;
}
void sleep_ms(int ms) {
    g_now += ms;
    ++g_sleeps;
    if (g_on_sleep) g_on_sleep();
}

#endif
