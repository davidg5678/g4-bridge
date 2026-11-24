/* Lists on-screen windows on the iMac with their level, owner and bounds, highest level
   first, plus the shielding window level a captured display uses. Diagnostic for
   anything drawing on top of the client's full-screen capture. */
#include <stdio.h>
#include <ApplicationServices/ApplicationServices.h>

int main(void) {
    printf("CGShieldingWindowLevel = %d\n", (int)CGShieldingWindowLevel());
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!list) { printf("no window list\n"); return 1; }
    for (CFIndex i = 0; i < CFArrayGetCount(list); i++) {
        CFDictionaryRef w = CFArrayGetValueAtIndex(list, i);
        int layer = 0; CFNumberGetValue(CFDictionaryGetValue(w, kCGWindowLayer), kCFNumberIntType, &layer);
        char owner[128] = "?";
        CFStringRef o = CFDictionaryGetValue(w, kCGWindowOwnerName);
        if (o) CFStringGetCString(o, owner, sizeof owner, kCFStringEncodingUTF8);
        CGRect b = CGRectZero;
        CFDictionaryRef bd = CFDictionaryGetValue(w, kCGWindowBounds);
        if (bd) CGRectMakeWithDictionaryRepresentation(bd, &b);
        printf("layer %11d  %-24s %5.0f,%-4.0f %4.0fx%-4.0f\n", layer, owner, b.origin.x, b.origin.y, b.size.width, b.size.height);
    }
    CFRelease(list);
    return 0;
}
