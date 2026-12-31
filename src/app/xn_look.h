// xn_look.h: the colours the launcher and the shader window share. AppKit only.
#ifndef XN_LOOK_H
#define XN_LOOK_H
#import <AppKit/AppKit.h>

static inline NSColor *xlRGB(int hex) {
  return [NSColor colorWithSRGBRed:((hex >> 16) & 255) / 255.0 green:((hex >> 8) & 255) / 255.0 blue:(hex & 255) / 255.0 alpha:1];
}
static inline NSColor *xlInk(void) { return xlRGB(0x11161C); }     // dark panels, the same in light and dark
static inline NSColor *xlSignal(void) { return xlRGB(0x7FE0B0); }  // Play, progress, and what the game really renders
static inline NSColor *xlOnInk(CGFloat a) { return [NSColor colorWithWhite:1 alpha:a]; }

#endif
