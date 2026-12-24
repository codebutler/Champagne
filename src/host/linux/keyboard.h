// Host keys as the guest knows them: Mac virtual key codes (positions, as
// evdev's codes are), CGEventFlags, and the characters of the user's layout.
//
// Ctrl is Command and Alt is Option, so Ctrl+S saves; the logo key is
// Control.
#pragma once

#include <cstdint>

struct xkb_context;
struct xkb_keymap;
struct xkb_state;

namespace champagne::host {

constexpr uint32_t kFlagNonCoalesced = 0x100, kFlagCapsLock = 0x10000, kFlagShift = 0x20000, kFlagControl = 0x40000,
                   kFlagOption = 0x80000, kFlagCommand = 0x100000;

// evdev key code -> Mac virtual key code. -1: a modifier, or a key the guest
// has no code for.
int mac_keycode(uint32_t evdev);

class Keyboard {
public:
    Keyboard();
    ~Keyboard();
    Keyboard(const Keyboard&) = delete;
    Keyboard& operator=(const Keyboard&) = delete;

    // The compositor's keymap; takes the file descriptor.
    void set_keymap(int fd, uint32_t size);
    void set_modifiers(uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group);
    uint32_t flags() const;
    // The character a key gives, as Cocoa's charactersIgnoringModifiers.
    uint32_t character(uint32_t evdev, int mac) const;
    // Whether a key held down is to come again and again.
    bool repeats(uint32_t evdev) const;

private:
    xkb_context* context_;
    xkb_keymap* keymap_ = nullptr;
    xkb_state* state_ = nullptr;
};

}  // namespace champagne::host
