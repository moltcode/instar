#import <AppKit/AppKit.h>

#include "instar_ffi.h"

V gpui_shell_visibility(int argc, V *args) {
    if (argc != 1) return VUNIT;
    NSApplication *app = [NSApplication sharedApplication];
    switch (instar_ffi_as_int(args[0])) {
        case 0: [app hide:nil]; break;
        case 1: [app hideOtherApplications:nil]; break;
        case 2: [app unhideAllApplications:nil]; break;
    }
    return VUNIT;
}
