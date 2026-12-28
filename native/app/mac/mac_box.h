/*
 * A notice on a Mac from a thread that isn't the main one.
 */
#ifndef NATIVE_APP_MAC_MAC_BOX_H
#define NATIVE_APP_MAC_MAC_BOX_H

/* Shown until its button or `seconds` are over (SDL's boxes are the main
 * thread's to draw there: with that one stuck they wait for good) */
void mac_box(const char *title, const char *msg, int seconds);

#endif
