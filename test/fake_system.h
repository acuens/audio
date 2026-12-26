/*
 * fake_system.h - a sound system for the tests, so that aaud_win.c and aaud_linux.c run everywhere and every time: with
 * devices that refuse formats, are busy, get lost and come back. build.sh puts this file before every source of the test
 * program; the libraries that a backend loads are then those of fake_system.c.
 */
#ifndef AAUD_FAKE_SYSTEM_H
#define AAUD_FAKE_SYSTEM_H

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* this file comes before the one that would say so */
#endif
#include <stdint.h>

#ifdef _WIN32
#define LoadLibraryExW aaud_test_load
#define GetProcAddress aaud_test_proc
#define FreeLibrary aaud_test_unload
#define QueryPerformanceCounter aaud_test_counter
#else
#define dlopen aaud_test_dlopen
#define dlsym aaud_test_dlsym
#define dlclose aaud_test_dlclose
#endif

enum {
    FAKE_NICE = 0,    /* takes every format */
    FAKE_STUBBORN = 1, /* only its own: 44100 Hz, s16, 2 channels */
    FAKE_ODD = 2,     /* only its own, which nobody can use: 11 channels */
    FAKE_BUSY = 3,
    FAKE_EMPTY = 4,   /* no device */
    FAKE_MISSING = 5, /* no library of the system */
    FAKE_POOR = 6,    /* the system has no memory left */
    FAKE_PIECES = 7,  /* takes every format; ALSA gives what has arrived in pieces, one after each wait, slower than it comes */
    FAKE_STUCK = 8    /* the same, and ALSA gives nothing of it */
};

/* two outputs, "Speakers" (the default) and "Headphones", and a microphone; for ALSA the monitor of the speakers, too */
void fake_reset(int mood);
void fake_mood(int mood); /* from now on; what is open stays */
void fake_unplug(int which); /* output 0 or 1, or the microphone, 2, is gone: every use of it fails; the default moves on */
void fake_replug(int which);
void fake_play_music(int on); /* another program plays, or stops to: a sawtooth of 1000 frames from 0 to 0.5 */
void fake_hang(uint32_t ms); /* the devices run on while the next call into the system takes so long */
void fake_hang_there(uint32_t ms); /* the same, for the next question to ALSA how much is there */
void fake_lie(uint64_t how); /* what the time of the next recorded packet is wrong by, in 100 ns; for ALSA: how many frames too
                              * many the card says it has, once */
#ifdef _WIN32
void fake_uptime(uint32_t ms); /* the computer has just started: its clock shows so much now; 0: the true time. No stream is open */
#else
#define fake_uptime(ms) (void)(ms)
#endif
uint32_t fake_heard(int which, float *pcm, uint32_t frames); /* what was played, 2 channels; how much there is */
int fake_open(void); /* objects that were not given back */
int fake_calls(void); /* devices opened since the reset */
extern const char *const fake_id[3]; /* as the backend gives them */

#endif
