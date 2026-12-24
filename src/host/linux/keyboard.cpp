#include "host/linux/keyboard.h"

#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#include <map>

namespace champagne::host {
namespace {

constexpr uint32_t kEvdevOffset = 8;        // xkb's code of a key is evdev's and this

bool is_ascii(uint32_t ch) { return ch > 0x20 && ch < 0x7F; }

// The keys that give no character of the layout's: NSFunctionKey's
// private-use characters and control characters. 0: the layout says.
uint32_t fixed_character(int mac) {
    static const std::map<int, uint32_t> table = {
        {0x24, '\r'},   {0x4C, 0x03},   {0x30, '\t'},   {0x33, 0x7F},   {0x35, 0x1B},   {0x75, 0xF728}, {0x73, 0xF729},
        {0x77, 0xF72B}, {0x74, 0xF72C}, {0x79, 0xF72D}, {0x7E, 0xF700}, {0x7D, 0xF701}, {0x7B, 0xF702}, {0x7C, 0xF703},
        {0x72, 0xF746}, {0x7A, 0xF704}, {0x78, 0xF705}, {0x63, 0xF706}, {0x76, 0xF707}, {0x60, 0xF708}, {0x61, 0xF709},
        {0x62, 0xF70A}, {0x64, 0xF70B}, {0x65, 0xF70C}, {0x6D, 0xF70D}, {0x67, 0xF70E}, {0x6F, 0xF70F}, {0x69, 0xF710},
        {0x6B, 0xF711}, {0x71, 0xF712},
    };
    auto it = table.find(mac);
    return it == table.end() ? 0 : it->second;
}

}  // namespace

int mac_keycode(uint32_t evdev) {
    static const std::map<uint32_t, int> table = {
        {KEY_ESC, 0x35},       {KEY_1, 0x12},          {KEY_2, 0x13},          {KEY_3, 0x14},
        {KEY_4, 0x15},         {KEY_5, 0x17},          {KEY_6, 0x16},          {KEY_7, 0x1A},
        {KEY_8, 0x1C},         {KEY_9, 0x19},          {KEY_0, 0x1D},          {KEY_MINUS, 0x1B},
        {KEY_EQUAL, 0x18},     {KEY_BACKSPACE, 0x33},  {KEY_TAB, 0x30},        {KEY_Q, 0x0C},
        {KEY_W, 0x0D},         {KEY_E, 0x0E},          {KEY_R, 0x0F},          {KEY_T, 0x11},
        {KEY_Y, 0x10},         {KEY_U, 0x20},          {KEY_I, 0x22},          {KEY_O, 0x1F},
        {KEY_P, 0x23},         {KEY_LEFTBRACE, 0x21},  {KEY_RIGHTBRACE, 0x1E}, {KEY_ENTER, 0x24},
        {KEY_A, 0x00},         {KEY_S, 0x01},          {KEY_D, 0x02},          {KEY_F, 0x03},
        {KEY_G, 0x05},         {KEY_H, 0x04},          {KEY_J, 0x26},          {KEY_K, 0x28},
        {KEY_L, 0x25},         {KEY_SEMICOLON, 0x29},  {KEY_APOSTROPHE, 0x27}, {KEY_GRAVE, 0x32},
        {KEY_BACKSLASH, 0x2A}, {KEY_Z, 0x06},          {KEY_X, 0x07},          {KEY_C, 0x08},
        {KEY_V, 0x09},         {KEY_B, 0x0B},          {KEY_N, 0x2D},          {KEY_M, 0x2E},
        {KEY_COMMA, 0x2B},     {KEY_DOT, 0x2F},        {KEY_SLASH, 0x2C},      {KEY_KPASTERISK, 0x43},
        {KEY_SPACE, 0x31},     {KEY_F1, 0x7A},         {KEY_F2, 0x78},         {KEY_F3, 0x63},
        {KEY_F4, 0x76},        {KEY_F5, 0x60},         {KEY_F6, 0x61},         {KEY_F7, 0x62},
        {KEY_F8, 0x64},        {KEY_F9, 0x65},         {KEY_F10, 0x6D},        {KEY_F11, 0x67},
        {KEY_F12, 0x6F},       {KEY_SYSRQ, 0x69},      {KEY_SCROLLLOCK, 0x6B}, {KEY_PAUSE, 0x71},
        {KEY_NUMLOCK, 0x47},   {KEY_KP7, 0x59},        {KEY_KP8, 0x5B},        {KEY_KP9, 0x5C},
        {KEY_KPMINUS, 0x4E},   {KEY_KP4, 0x56},        {KEY_KP5, 0x57},        {KEY_KP6, 0x58},
        {KEY_KPPLUS, 0x45},    {KEY_KP1, 0x53},        {KEY_KP2, 0x54},        {KEY_KP3, 0x55},
        {KEY_KP0, 0x52},       {KEY_KPDOT, 0x41},      {KEY_KPENTER, 0x4C},    {KEY_KPSLASH, 0x4B},
        {KEY_KPEQUAL, 0x51},   {KEY_102ND, 0x0A},      {KEY_HOME, 0x73},       {KEY_UP, 0x7E},
        {KEY_PAGEUP, 0x74},    {KEY_LEFT, 0x7B},       {KEY_RIGHT, 0x7C},      {KEY_END, 0x77},
        {KEY_DOWN, 0x7D},      {KEY_PAGEDOWN, 0x79},   {KEY_INSERT, 0x72},     {KEY_DELETE, 0x75},
        {KEY_RO, 0x5E},        {KEY_YEN, 0x5D},        {KEY_KPCOMMA, 0x5F},
    };
    auto it = table.find(evdev);
    return it == table.end() ? -1 : it->second;
}

Keyboard::Keyboard() : context_(xkb_context_new(XKB_CONTEXT_NO_FLAGS)) {}

Keyboard::~Keyboard() {
    xkb_state_unref(state_);
    xkb_keymap_unref(keymap_);
    xkb_context_unref(context_);
}

void Keyboard::set_keymap(int fd, uint32_t size) {
    void* p = size ? mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    ::close(fd);
    if (p == MAP_FAILED) return;
    xkb_keymap* keymap = xkb_keymap_new_from_buffer(context_, static_cast<const char*>(p), size - 1,
                                                    XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(p, size);
    if (!keymap) return;
    xkb_state_unref(state_);
    xkb_keymap_unref(keymap_);
    keymap_ = keymap;
    state_ = xkb_state_new(keymap);
}

void Keyboard::set_modifiers(uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
    if (state_) xkb_state_update_mask(state_, depressed, latched, locked, 0, 0, group);
}

uint32_t Keyboard::flags() const {
    uint32_t f = kFlagNonCoalesced;
    if (!state_) return f;
    auto on = [&](const char* name) { return xkb_state_mod_name_is_active(state_, name, XKB_STATE_MODS_EFFECTIVE) > 0; };
    if (on(XKB_MOD_NAME_SHIFT)) f |= kFlagShift;
    if (on(XKB_MOD_NAME_CTRL)) f |= kFlagCommand;
    if (on(XKB_MOD_NAME_ALT)) f |= kFlagOption;
    if (on(XKB_MOD_NAME_LOGO)) f |= kFlagControl;
    if (on(XKB_MOD_NAME_CAPS)) f |= kFlagCapsLock;
    return f;
}

uint32_t Keyboard::character(uint32_t evdev, int mac) const {
    if (uint32_t ch = fixed_character(mac)) return ch;
    if (!state_) return 0;
    const xkb_keycode_t key = evdev + kEvdevOffset;
    const uint32_t ch = xkb_keysym_to_utf32(xkb_state_key_get_one_sym(state_, key));
    if (ch < 0x80 || !(flags() & kFlagCommand)) return ch;
    // A shortcut on a layout without Latin letters is the Latin key's.
    for (xkb_layout_index_t layout = 0; layout < xkb_keymap_num_layouts_for_key(keymap_, key); layout++) {
        const xkb_keysym_t* syms = nullptr;
        if (xkb_keymap_key_get_syms_by_level(keymap_, key, layout, 0, &syms) != 1) continue;
        if (uint32_t latin = xkb_keysym_to_utf32(syms[0]); is_ascii(latin)) return latin;
    }
    return ch;
}

bool Keyboard::repeats(uint32_t evdev) const { return !keymap_ || xkb_keymap_key_repeats(keymap_, evdev + kEvdevOffset); }

}  // namespace champagne::host
