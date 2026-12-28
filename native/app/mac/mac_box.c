/*
 * A notice on a Mac from a thread that isn't the main one (mac_box.h): the
 * system draws it, in a process of its own.
 */
#include "native/app/mac/mac_box.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreFoundation/CFUserNotification.h>
#include <stddef.h>

void mac_box(const char *title, const char *msg, int seconds)
{
    CFStringRef t = CFStringCreateWithCString(NULL, title, kCFStringEncodingUTF8);
    CFStringRef m = CFStringCreateWithCString(NULL, msg, kCFStringEncodingUTF8);
    CFOptionFlags how = 0;
    if (t && m) {
        CFUserNotificationDisplayAlert(seconds, kCFUserNotificationStopAlertLevel, NULL, NULL, NULL, t, m, NULL, NULL,
                                       NULL, &how);
    }
    if (t) {
        CFRelease(t);
    }
    if (m) {
        CFRelease(m);
    }
}
