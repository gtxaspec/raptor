/*
 * rod_release.h -- give back the memory of an overlay that shows nothing
 */

#ifndef ROD_RELEASE_H
#define ROD_RELEASE_H

#include <rss_ipc.h>

#include <stdbool.h>
#include <stdint.h>

/*
 * Give back the memory of an overlay's two pictures and keep the file: it
 * reads as blank, and drawing takes the memory again. Where the kernel cannot
 * do it, they stay as they are: false.
 */
bool rod_release_pictures(rss_osd_shm_t *shm, uint32_t width, uint32_t height);

/*
 * Take the memory before drawing. False when there is no room for it beside what
 * the other files in /dev/shm have still to take; nothing is taken then, and a
 * write to the pictures could be a SIGBUS.
 */
bool rod_take_pictures(rss_osd_shm_t *shm, uint32_t width, uint32_t height);

/*
 * The same question for an overlay that is about to be created, as that writes to
 * all of it. What a file of this name and size holds is used again. Without room
 * the file is gone, so that rvd does not go on showing it.
 */
bool rod_overlay_has_room(const char *name, uint32_t width, uint32_t height);

#endif /* ROD_RELEASE_H */
