// The Windows host layer (Win32, no POSIX emulation underneath).
//
// Host paths are UTF-8 with '/' separators ("C:/Users/me/.champagne/overlay/etc");
// backslashes before the first '/' are separators too, so "C:\dir" given on
// the command line works. Every name below the drive is stored on NTFS
// as the guest wrote it: characters NTFS forbids (controls, < > : " \ | ? *),
// a trailing space or dot, and bytes that aren't UTF-8 map to U+F000 + byte
// (the Cygwin / WSL convention), and back when a directory is listed.
//
// Symlinks are never NTFS symlinks (they need a privilege, and Windows would
// follow them): a symlink is a small file with the system attribute holding
// "!<symlink>" and the target. Extended attributes are alternate data
// streams. Descriptors are Champagne's own: files (overlapped handles, with
// the position kept here, so pread never moves it), the console, host pipes,
// in-process pipes and socket pairs (every guest process lives in this one
// host process), and the /dev devices.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <deque>
#include <map>
#include <mutex>

#include "core/abi/bsd.h"
#include "core/abi/errno.h"
#include "host/host.h"

#pragma comment(lib, "bcrypt")

namespace champagne::host {
namespace {

using namespace champagne::abi;

// ---- errors -----------------------------------------------------------------

int darwin_errno(DWORD e) {
    switch (e) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_DRIVE: case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME: case ERROR_INVALID_NAME: case ERROR_BAD_PATHNAME:
        return kENOENT;
    case ERROR_ACCESS_DENIED: case ERROR_PRIVILEGE_NOT_HELD: return kEACCES;
    case ERROR_ALREADY_EXISTS: case ERROR_FILE_EXISTS: return kEEXIST;
    case ERROR_DIR_NOT_EMPTY: return kENOTEMPTY;
    case ERROR_DIRECTORY: return kENOTDIR;
    case ERROR_INVALID_HANDLE: return kEBADF;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: case ERROR_COMMITMENT_LIMIT: return kENOMEM;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return kENOSPC;
    case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: case ERROR_BUSY: return kEBUSY;
    case ERROR_INVALID_PARAMETER: case ERROR_NEGATIVE_SEEK: return kEINVAL;
    case ERROR_NOT_SAME_DEVICE: return kEXDEV;
    case ERROR_BROKEN_PIPE: case ERROR_NO_DATA: case ERROR_PIPE_NOT_CONNECTED: return kEPIPE;
    case ERROR_FILENAME_EXCED_RANGE: return kENAMETOOLONG;
    case ERROR_NOT_SUPPORTED: case ERROR_INVALID_FUNCTION: return kENOTSUP;
    case ERROR_WRITE_PROTECT: return kEROFS;
    case ERROR_CANT_RESOLVE_FILENAME: return kELOOP;
    case ERROR_TOO_MANY_OPEN_FILES: return kEMFILE;
    case ERROR_HANDLE_EOF: return 0;
    default: return kEIO;
    }
}

int fail() { return -darwin_errno(GetLastError()); }

// ---- strings and paths ----------------------------------------------------------

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w, size_t len) {
    if (!len) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, int(len), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, int(len), s.data(), n, nullptr, nullptr);
    return s;
}
std::string narrow(const std::wstring& w) { return narrow(w.data(), w.size()); }

constexpr wchar_t kEscape = 0xF000;

bool forbidden(unsigned char c) {
    return (c >= 1 && c < 0x20) || std::strchr("<>:\"\\|?*", c) != nullptr;
}

void put_utf16(std::wstring& out, uint32_t cp) {
    if (cp >= 0x10000) {
        cp -= 0x10000;
        out += wchar_t(0xD800 + (cp >> 10));
        out += wchar_t(0xDC00 + (cp & 0x3FF));
    } else {
        out += wchar_t(cp);
    }
}

// One guest name -> its NTFS name.
std::wstring escape_name(std::string_view name) {
    std::wstring out;
    out.reserve(name.size());
    size_t i = 0;
    while (i < name.size()) {
        auto c = uint8_t(name[i]);
        if (c < 0x80) {
            bool last = i + 1 == name.size();
            if (forbidden(c) || (last && (c == ' ' || c == '.'))) out += wchar_t(kEscape + c);
            else out += wchar_t(c);
            i++;
            continue;
        }
        // a UTF-8 sequence, or a stray byte
        int len = c >= 0xF0 && c < 0xF8 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
        uint32_t cp = len == 4 ? c & 7u : len == 3 ? c & 15u : c & 31u;
        bool ok = len && i + size_t(len) <= name.size();
        for (int k = 1; ok && k < len; k++) {
            auto d = uint8_t(name[i + size_t(k)]);
            if ((d & 0xC0) != 0x80) ok = false;
            cp = cp << 6 | (d & 0x3Fu);
        }
        if (ok && ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
                   (cp >= 0xD800 && cp < 0xE000) || (cp >= kEscape && cp <= kEscape + 0xFF)))
            ok = false;
        if (!ok) {
            out += wchar_t(kEscape + c);
            i++;
            continue;
        }
        put_utf16(out, cp);
        i += size_t(len);
    }
    return out;
}

// An NTFS name -> the guest's bytes.
std::string unescape_name(const wchar_t* w, size_t n) {
    std::string out;
    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i < n && !(w[i] >= kEscape && w[i] <= kEscape + 0xFF)) continue;
        out += narrow(w + start, i - start);
        if (i < n) out += char(w[i] - kEscape);
        start = i + 1;
    }
    return out;
}

std::string current_dir() {
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetCurrentDirectoryW(DWORD(std::size(buf)), buf);
    std::string s = narrow(buf, n);
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

// A host path -> an extended-length Win32 path.
std::wstring wpath(const std::string& path) {
    std::string p = path;
    size_t first_slash = p.find('/');
    for (size_t i = 0; i < std::min(first_slash, p.size()); i++)
        if (p[i] == '\\') p[i] = '/';
    std::wstring prefix;
    size_t rest = 0;
    if (p.size() >= 2 && p[1] == ':' && std::isalpha(uint8_t(p[0]))) {
        prefix = L"\\\\?\\" + widen(p.substr(0, 2));
        rest = 2;
    } else if (p.rfind("//?/", 0) == 0 && p.size() >= 6 && p[5] == ':') {
        prefix = L"\\\\?\\" + widen(p.substr(4, 2));
        rest = 6;
    } else if (p.rfind("//", 0) == 0) {
        size_t a = p.find('/', 2), b = a == std::string::npos ? a : p.find('/', a + 1);
        if (b == std::string::npos) b = p.size();
        std::string unc = p.substr(2, b - 2);
        std::replace(unc.begin(), unc.end(), '/', '\\');
        prefix = L"\\\\?\\UNC\\" + widen(unc);
        rest = b;
    } else if (!p.empty() && p[0] == '/') {
        prefix = L"\\\\?\\" + widen(current_dir().substr(0, 2));
    } else {
        return wpath(current_dir() + "/" + p);
    }
    std::vector<std::string_view> parts;
    std::string_view v(p);
    while (rest < v.size()) {
        size_t e = v.find('/', rest);
        if (e == std::string_view::npos) e = v.size();
        std::string_view c = v.substr(rest, e - rest);
        if (c == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!c.empty() && c != ".") {
            parts.push_back(c);
        }
        rest = e + 1;
    }
    std::wstring out = prefix;
    for (auto c : parts) out += L"\\" + escape_name(c);
    if (parts.empty()) out += L"\\";
    return out;
}

// A Win32 path (from the system) -> a host path.
std::string host_path(std::wstring w) {
    if (w.rfind(L"\\\\?\\UNC\\", 0) == 0) w = L"\\\\" + w.substr(8);
    else if (w.rfind(L"\\\\?\\", 0) == 0) w = w.substr(4);
    std::string out;
    size_t i = 0;
    while (i <= w.size()) {
        size_t e = w.find(L'\\', i);
        if (e == std::wstring::npos) e = w.size();
        if (i) out += '/';
        out += unescape_name(w.data() + i, e - i);
        i = e + 1;
    }
    return out;
}

int64_t ns_of(int64_t filetime) { return (filetime - 116444736000000000LL) * 100; }
int64_t ns_of(const FILETIME& f) { return ns_of(int64_t(uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime)); }
FILETIME filetime_of(int64_t ns) {
    uint64_t t = uint64_t(ns / 100 + 116444736000000000LL);
    return FILETIME{DWORD(t), DWORD(t >> 32)};
}

// ---- symlinks ------------------------------------------------------------------

constexpr char kLinkMagic[] = "!<symlink>";
constexpr size_t kLinkMagicLen = sizeof kLinkMagic - 1;
constexpr int64_t kMaxLink = 4096;

bool may_be_link(DWORD attrs, int64_t size) {
    return (attrs & FILE_ATTRIBUTE_SYSTEM) && !(attrs & FILE_ATTRIBUTE_DIRECTORY) && size > int64_t(kLinkMagicLen) &&
           size <= int64_t(kLinkMagicLen) + kMaxLink;
}

// The target of the symlink file at `w`, or nullopt if it isn't one.
std::optional<std::string> read_link(const std::wstring& w) {
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    char buf[kLinkMagicLen + kMaxLink];
    DWORD n = 0;
    BOOL ok = ReadFile(h, buf, DWORD(sizeof buf), &n, nullptr);
    CloseHandle(h);
    if (!ok || n <= kLinkMagicLen || std::memcmp(buf, kLinkMagic, kLinkMagicLen) != 0) return std::nullopt;
    return std::string(buf + kLinkMagicLen, n - kLinkMagicLen);
}

// ---- stat ------------------------------------------------------------------------

struct StatBasic {                  // FILE_STAT_BASIC_INFORMATION (Windows 11 24H2)
    LARGE_INTEGER FileId, CreationTime, LastAccessTime, LastWriteTime, ChangeTime, AllocationSize, EndOfFile;
    ULONG FileAttributes, ReparseTag, NumberOfLinks, DeviceType, DeviceCharacteristics, Reserved;
    LARGE_INTEGER VolumeSerialNumber;
    uint8_t FileId128[16];
};
using GetInfoByName = BOOL(WINAPI*)(PCWSTR, int, PVOID, ULONG);

GetInfoByName info_by_name() {
    static const auto fn = reinterpret_cast<GetInfoByName>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetFileInformationByName")));
    return fn;
}

void fill(FileStat* st, DWORD attrs, int64_t size, int64_t ctime, int64_t atime, int64_t mtime, int64_t chtime,
          uint64_t dev, uint64_t ino, uint32_t nlink) {
    *st = FileStat{};
    st->dev = dev;
    st->ino = ino;
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) st->mode = kS_IFDIR | 0755;
    else st->mode = kS_IFREG | ((attrs & FILE_ATTRIBUTE_READONLY) ? 0444 : 0644);
    st->nlink = nlink ? nlink : 1;
    st->size = (attrs & FILE_ATTRIBUTE_DIRECTORY) ? 0 : size;
    st->blocks = (st->size + 511) / 512;
    st->blksize = 4096;
    if (attrs & FILE_ATTRIBUTE_HIDDEN) st->flags |= 0x8000;     // UF_HIDDEN
    st->birthtime_ns = ns_of(ctime);
    st->atime_ns = ns_of(atime);
    st->mtime_ns = ns_of(mtime);
    st->ctime_ns = chtime ? ns_of(chtime) : st->mtime_ns;
}

int stat_handle(HANDLE h, FileStat* st) {
    FILE_BASIC_INFO b;
    BY_HANDLE_FILE_INFORMATION i;
    if (!GetFileInformationByHandle(h, &i)) return fail();
    int64_t chtime = 0;
    if (GetFileInformationByHandleEx(h, FileBasicInfo, &b, sizeof b)) chtime = b.ChangeTime.QuadPart;
    auto ft = [](const FILETIME& f) { return int64_t(uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime); };
    fill(st, i.dwFileAttributes, int64_t(uint64_t(i.nFileSizeHigh) << 32 | i.nFileSizeLow), ft(i.ftCreationTime),
         ft(i.ftLastAccessTime), ft(i.ftLastWriteTime), chtime, i.dwVolumeSerialNumber,
         uint64_t(i.nFileIndexHigh) << 32 | i.nFileIndexLow, i.nNumberOfLinks);
    return 0;
}

// stat by name without following symlink files (lstat).
int stat_path(const std::wstring& w, FileStat* st) {
    bool done = false;
    DWORD attrs = INVALID_FILE_ATTRIBUTES;
    if (auto fn = info_by_name()) {
        StatBasic b;
        if (fn(w.c_str(), 3 /* FileStatBasicByNameInfo */, &b, sizeof b)) {
            fill(st, b.FileAttributes, b.EndOfFile.QuadPart, b.CreationTime.QuadPart, b.LastAccessTime.QuadPart,
                 b.LastWriteTime.QuadPart, b.ChangeTime.QuadPart, uint64_t(b.VolumeSerialNumber.QuadPart),
                 uint64_t(b.FileId.QuadPart), b.NumberOfLinks);
            attrs = b.FileAttributes;
            done = true;
        } else {
            DWORD e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME) return -kENOENT;
        }
    }
    if (!done) {
        HANDLE h = CreateFileW(w.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) return fail();
        int r = stat_handle(h, st);
        CloseHandle(h);
        if (r < 0) return r;
    }
    if (!done) attrs = GetFileAttributesW(w.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && may_be_link(attrs, st->size)) {
        if (auto t = read_link(w)) {
            st->mode = kS_IFLNK | 0755;
            st->size = int64_t(t->size());
            st->blocks = 1;
        }
    }
    return 0;
}

// ---- devices -------------------------------------------------------------------------

enum class Dev { None, Null, Zero, Random, Tty };

Dev device(const std::string& path) {
    if (path == "/dev/null") return Dev::Null;
    if (path == "/dev/zero") return Dev::Zero;
    if (path == "/dev/random" || path == "/dev/urandom") return Dev::Random;
    if (path == "/dev/tty") return Dev::Tty;
    return Dev::None;
}

uint64_t dev_rdev(const std::string& path) {
    auto mk = [](uint32_t major, uint32_t minor) { return uint64_t(major) << 24 | minor; };
    if (path == "/dev/null") return mk(3, 2);
    if (path == "/dev/zero") return mk(3, 3);
    if (path == "/dev/random") return mk(14, 0);
    if (path == "/dev/urandom") return mk(14, 1);
    return mk(2, 0);
}

void device_stat(const std::string& path, FileStat* st) {
    *st = FileStat{};
    st->dev = 1;
    st->ino = dev_rdev(path);
    st->mode = kS_IFCHR | 0666;
    st->nlink = 1;
    st->rdev = dev_rdev(path);
    st->blksize = 131072;
}

// ---- in-process pipes -------------------------------------------------------------

std::mutex g_pipe_mutex;
std::condition_variable g_pipe_cv;

HANDLE pipe_event() {             // set whenever any pipe changes; poll() waits on it
    static HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return e;
}

struct Pipe {                     // one direction, guarded by g_pipe_mutex
    static constexpr size_t kCapacity = 65536;
    std::deque<uint8_t> buf;
    int readers = 0, writers = 0;
};

void pipes_changed() {
    g_pipe_cv.notify_all();
    SetEvent(pipe_event());
}

// ---- descriptors -----------------------------------------------------------------

enum class Kind { File, Console, HostPipe, Pipe, Device };

struct Fd {
    Kind kind = Kind::File;
    HANDLE h = INVALID_HANDLE_VALUE;
    bool own = true;
    bool overlapped = false;        // File: opened with FILE_FLAG_OVERLAPPED, position kept in pos
    bool append = false, nonblock = false, socket = false;
    bool readable = true, writable = true;
    int64_t pos = 0;
    Dev dev = Dev::None;
    std::string dev_path;
    std::shared_ptr<Pipe> in, out; // Pipe: what this end reads and writes
    std::string pending;            // Console: input read but not yet returned
    std::mutex m;                   // File: position

    ~Fd() {
        if (own && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (in || out) {
            std::lock_guard g(g_pipe_mutex);
            if (in) in->readers--;
            if (out) out->writers--;
            pipes_changed();
        }
    }
};

using FdRef = std::shared_ptr<Fd>;

struct FdTable {
    std::mutex m;
    std::map<int, FdRef> fds;
    FdTable() {
        SetConsoleOutputCP(CP_UTF8);
        for (int i = 0; i < 3; i++) {
            HANDLE h = GetStdHandle(i == 0 ? STD_INPUT_HANDLE : i == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE);
            if (h == nullptr || h == INVALID_HANDLE_VALUE) continue;
            auto f = std::make_shared<Fd>();
            f->h = h;
            f->own = false;
            DWORD mode;
            switch (GetFileType(h)) {
            case FILE_TYPE_CHAR:
                f->kind = GetConsoleMode(h, &mode) ? Kind::Console : Kind::Device;
                if (f->kind == Kind::Device) f->dev = Dev::Null, f->dev_path = "/dev/null";
                if (f->kind == Kind::Console && i > 0)
                    SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT);
                break;
            case FILE_TYPE_PIPE: f->kind = Kind::HostPipe; break;
            default: f->kind = Kind::File; break;
            }
            fds[i] = f;
        }
    }
    int add(FdRef f) {
        std::lock_guard g(m);
        int n = 3;
        while (fds.count(n)) n++;
        fds[n] = std::move(f);
        return n;
    }
    FdRef get(int n) {
        std::lock_guard g(m);
        auto it = fds.find(n);
        return it == fds.end() ? nullptr : it->second;
    }
};

FdTable& table() {
    static FdTable t;
    return t;
}

HANDLE thread_event() {
    thread_local struct Ev {
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ~Ev() { CloseHandle(h); }
    } ev;
    return ev.h;
}

// A high-resolution waitable timer for this thread (nullptr before Windows 10 1803).
HANDLE wait_timer() {
    thread_local struct Timer {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        ~Timer() {
            if (h) CloseHandle(h);
        }
    } t;
    return t.h;
}

// Overlapped I/O at an offset (-1: append at the end), waiting for it to finish.
int64_t io_at(Fd& f, bool write, void* buf, size_t n, int64_t off) {
    if (n > 0x7FFFFFFF) n = 0x7FFFFFFF;
    OVERLAPPED ov{};
    if (off == -1) {
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(f.h, &sz)) return fail();
        off = sz.QuadPart;
    }
    ov.Offset = DWORD(uint64_t(off));
    ov.OffsetHigh = DWORD(uint64_t(off) >> 32);
    ov.hEvent = thread_event();
    ResetEvent(ov.hEvent);
    DWORD done = 0;
    BOOL ok = write ? WriteFile(f.h, buf, DWORD(n), &done, &ov) : ReadFile(f.h, buf, DWORD(n), &done, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(f.h, &ov, &done, TRUE);
    if (!ok) {
        DWORD e = GetLastError();
        if (e == ERROR_HANDLE_EOF) return 0;
        return -darwin_errno(e);
    }
    return int64_t(done);
}

int64_t random_bytes(void* buf, size_t n) {
    if (BCryptGenRandom(nullptr, static_cast<PUCHAR>(buf), ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        return -kEIO;
    return int64_t(n);
}

// Console input: whole lines from ReadConsoleW, as UTF-8 with \n line ends.
int64_t console_read(Fd& f, void* buf, size_t n) {
    if (f.pending.empty()) {
        wchar_t w[4096];
        DWORD got = 0;
        if (!ReadConsoleW(f.h, w, DWORD(std::size(w)), &got, nullptr)) return fail();
        std::string s = narrow(w, got);
        std::string t;
        for (char c : s)
            if (c != '\r') t += c;
        if (t == "\x1a\n" || t == "\x1a") return 0;    // Ctrl-Z: end of file
        f.pending = std::move(t);
        if (f.pending.empty()) return 0;
    }
    size_t k = std::min(n, f.pending.size());
    std::memcpy(buf, f.pending.data(), k);
    f.pending.erase(0, k);
    return int64_t(k);
}

int64_t pipe_read(Fd& f, void* buf, size_t n) {
    if (!f.in) return -kEBADF;
    std::unique_lock g(g_pipe_mutex);
    while (f.in->buf.empty()) {
        if (f.in->writers == 0) return 0;
        if (f.nonblock) return -kEAGAIN;
        g_pipe_cv.wait(g);
    }
    size_t k = std::min(n, f.in->buf.size());
    std::copy_n(f.in->buf.begin(), k, static_cast<uint8_t*>(buf));
    f.in->buf.erase(f.in->buf.begin(), f.in->buf.begin() + ptrdiff_t(k));
    pipes_changed();
    return int64_t(k);
}

// Writes never block (one host thread runs every guest thread): a blocking
// write takes everything, a non-blocking one what fits.
int64_t pipe_write(Fd& f, const void* buf, size_t n) {
    if (!f.out) return -kEBADF;
    std::lock_guard g(g_pipe_mutex);
    if (f.out->readers == 0) return -kEPIPE;
    size_t k = n;
    if (f.nonblock) {
        size_t room = f.out->buf.size() < Pipe::kCapacity ? Pipe::kCapacity - f.out->buf.size() : 0;
        if (!room && n) return -kEAGAIN;
        k = std::min(n, room);
    }
    auto p = static_cast<const uint8_t*>(buf);
    f.out->buf.insert(f.out->buf.end(), p, p + k);
    pipes_changed();
    return int64_t(k);
}

bool console_input_ready(HANDLE h) {
    DWORD mode = 0, count = 0;
    GetConsoleMode(h, &mode);
    if (!GetNumberOfConsoleInputEvents(h, &count) || !count) return false;
    std::vector<INPUT_RECORD> recs(count);
    DWORD got = 0;
    if (!PeekConsoleInputW(h, recs.data(), count, &got)) return false;
    // drop leading events that aren't typed characters
    DWORD drop = 0;
    while (drop < got && !(recs[drop].EventType == KEY_EVENT && recs[drop].Event.KeyEvent.bKeyDown &&
                           recs[drop].Event.KeyEvent.uChar.UnicodeChar))
        drop++;
    if (drop) {
        DWORD dropped;
        std::vector<INPUT_RECORD> sink(drop);
        ReadConsoleInputW(h, sink.data(), drop, &dropped);
    }
    for (DWORD i = drop; i < got; i++) {
        const auto& k = recs[i].Event.KeyEvent;
        if (recs[i].EventType != KEY_EVENT || !k.bKeyDown || !k.uChar.UnicodeChar) continue;
        if (!(mode & ENABLE_LINE_INPUT) || k.uChar.UnicodeChar == L'\r' || k.uChar.UnicodeChar == 0x1A) return true;
    }
    return false;
}

}  // namespace

// ---- memory ---------------------------------------------------------------

size_t page_size() {
    static const size_t p = [] {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        return size_t(si.dwPageSize);
    }();
    return p;
}

uint8_t* allocate(size_t size) {
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
}

void release(uint8_t* p, size_t) {
    if (p) VirtualFree(p, 0, MEM_RELEASE);
}

SharedMemory SharedMemory::create(size_t size) {
    SharedMemory m;
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, DWORD(uint64_t(size) >> 32),
                                  DWORD(size), nullptr);
    if (!h) return m;
    void* p = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size);
    if (!p) {
        CloseHandle(h);
        return m;
    }
    m.data_ = static_cast<uint8_t*>(p);
    m.size_ = size;
    m.handle_ = reinterpret_cast<intptr_t>(h);
    return m;
}

SharedMemory::SharedMemory(SharedMemory&& o) noexcept { *this = std::move(o); }

SharedMemory& SharedMemory::operator=(SharedMemory&& o) noexcept {
    if (this != &o) {
        this->~SharedMemory();
        data_ = o.data_;
        size_ = o.size_;
        handle_ = o.handle_;
        o.data_ = nullptr;
        o.size_ = 0;
        o.handle_ = -1;
    }
    return *this;
}

SharedMemory::~SharedMemory() {
    if (data_) UnmapViewOfFile(data_);
    if (handle_ != -1) CloseHandle(reinterpret_cast<HANDLE>(handle_));
    data_ = nullptr;
    handle_ = -1;
}

// ---- time -----------------------------------------------------------------

uint64_t monotonic_ns() {
    static const uint64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return uint64_t(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    uint64_t t = uint64_t(c.QuadPart);
    return t / freq * 1000000000 + t % freq * 1000000000 / freq;
}

uint64_t thread_cpu_ns() {
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return 0;
    auto ticks = [](const FILETIME& f) { return uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) * 100;
}

RealTime realtime() {
    FILETIME f;
    GetSystemTimePreciseAsFileTime(&f);
    int64_t ns = ns_of(f);
    return {ns / 1000000000, ns % 1000000000};
}

// ---- files ----------------------------------------------------------------

namespace fs {

int open(const std::string& path, uint32_t flags, uint32_t mode) {
    auto f = std::make_shared<Fd>();
    uint32_t acc = flags & kO_ACCMODE;
    f->readable = acc != kO_WRONLY;
    f->writable = acc != kO_RDONLY;
    f->nonblock = flags & kO_NONBLOCK;
    f->append = flags & kO_APPEND;
    if (Dev d = device(path); d != Dev::None) {
        f->kind = Kind::Device;
        f->dev = d;
        f->dev_path = path;
        return table().add(f);
    }
    std::wstring w = wpath(path);
    DWORD access = (f->readable ? GENERIC_READ : 0) | (f->writable ? GENERIC_WRITE : 0) | FILE_READ_ATTRIBUTES;
    DWORD disp = OPEN_EXISTING;
    if (flags & kO_CREAT) disp = (flags & kO_EXCL) ? CREATE_NEW : (flags & kO_TRUNC) ? CREATE_ALWAYS : OPEN_ALWAYS;
    else if (flags & kO_TRUNC) disp = TRUNCATE_EXISTING;
    DWORD attrs = FILE_ATTRIBUTE_NORMAL;
    if ((flags & kO_CREAT) && !(mode & 0222)) attrs = FILE_ATTRIBUTE_READONLY;
    DWORD fl = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED;
    if (flags & (kO_NOFOLLOW | kO_SYMLINK)) fl |= FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE h = CreateFileW(w.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, disp,
                           attrs | fl, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        // a directory opened for writing, or created over
        if (e == ERROR_ACCESS_DENIED) {
            DWORD a = GetFileAttributesW(w.c_str());
            if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return -kEISDIR;
        }
        return -darwin_errno(e);
    }
    BY_HANDLE_FILE_INFORMATION info;
    if ((flags & kO_DIRECTORY) && GetFileInformationByHandle(h, &info) &&
        !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        CloseHandle(h);
        return -kENOTDIR;
    }
    f->h = h;
    f->overlapped = true;
    return table().add(f);
}

int close(int fd) {
    auto& t = table();
    FdRef f;
    {
        std::lock_guard g(t.m);
        auto it = t.fds.find(fd);
        if (it == t.fds.end()) return -kEBADF;
        f = std::move(it->second);
        t.fds.erase(it);
    }
    return 0;
}

int64_t read(int fd, void* buf, size_t n) {
    FdRef f = table().get(fd);
    if (!f || !f->readable) return -kEBADF;
    switch (f->kind) {
    case Kind::File:
        if (f->overlapped) {
            std::lock_guard g(f->m);
            int64_t r = io_at(*f, false, buf, n, f->pos);
            if (r > 0) f->pos += r;
            return r;
        } else {
            DWORD got = 0;
            if (!ReadFile(f->h, buf, DWORD(std::min<size_t>(n, 0x7FFFFFFF)), &got, nullptr)) {
                DWORD e = GetLastError();
                return e == ERROR_HANDLE_EOF || e == ERROR_BROKEN_PIPE ? 0 : -darwin_errno(e);
            }
            return got;
        }
    case Kind::HostPipe: {
        if (f->nonblock) {
            DWORD avail = 0;
            if (!PeekNamedPipe(f->h, nullptr, 0, nullptr, &avail, nullptr))
                return GetLastError() == ERROR_BROKEN_PIPE ? 0 : fail();
            if (!avail) return -kEAGAIN;
            n = std::min<size_t>(n, avail);
        }
        DWORD got = 0;
        if (!ReadFile(f->h, buf, DWORD(std::min<size_t>(n, 0x7FFFFFFF)), &got, nullptr))
            return GetLastError() == ERROR_BROKEN_PIPE ? 0 : fail();
        return got;
    }
    case Kind::Console: return console_read(*f, buf, n);
    case Kind::Pipe: return pipe_read(*f, buf, n);
    case Kind::Device:
        switch (f->dev) {
        case Dev::Zero: std::memset(buf, 0, n); return int64_t(n);
        case Dev::Random: return random_bytes(buf, n);
        case Dev::Tty: return read(0, buf, n);
        default: return 0;
        }
    }
    return -kEBADF;
}

int64_t write(int fd, const void* buf, size_t n) {
    FdRef f = table().get(fd);
    if (!f || !f->writable) return -kEBADF;
    switch (f->kind) {
    case Kind::File:
        if (f->overlapped) {
            std::lock_guard g(f->m);
            int64_t r = io_at(*f, true, const_cast<void*>(buf), n, f->append ? -1 : f->pos);
            if (r > 0) {
                if (f->append) {
                    LARGE_INTEGER sz;
                    if (GetFileSizeEx(f->h, &sz)) f->pos = sz.QuadPart;
                } else {
                    f->pos += r;
                }
            }
            return r;
        }
        [[fallthrough]];
    case Kind::Console:
    case Kind::HostPipe: {
        DWORD done = 0;
        if (!WriteFile(f->h, buf, DWORD(std::min<size_t>(n, 0x7FFFFFFF)), &done, nullptr)) return fail();
        return done;
    }
    case Kind::Pipe: return pipe_write(*f, buf, n);
    case Kind::Device:
        if (f->dev == Dev::Tty) return write(1, buf, n);
        return int64_t(n);
    }
    return -kEBADF;
}

int64_t pread(int fd, void* buf, size_t n, int64_t off) {
    FdRef f = table().get(fd);
    if (!f || !f->readable) return -kEBADF;
    if (off < 0) return -kEINVAL;
    if (f->kind == Kind::Device) return read(fd, buf, n);
    if (f->kind != Kind::File) return -kESPIPE;
    if (!f->overlapped) {
        OVERLAPPED ov{};
        ov.Offset = DWORD(uint64_t(off));
        ov.OffsetHigh = DWORD(uint64_t(off) >> 32);
        DWORD got = 0;
        if (!ReadFile(f->h, buf, DWORD(std::min<size_t>(n, 0x7FFFFFFF)), &got, &ov))
            return GetLastError() == ERROR_HANDLE_EOF ? 0 : fail();
        return got;
    }
    return io_at(*f, false, buf, n, off);
}

int64_t pwrite(int fd, const void* buf, size_t n, int64_t off) {
    FdRef f = table().get(fd);
    if (!f || !f->writable) return -kEBADF;
    if (off < 0) return -kEINVAL;
    if (f->kind == Kind::Device) return write(fd, buf, n);
    if (f->kind != Kind::File || !f->overlapped) return -kESPIPE;
    return io_at(*f, true, const_cast<void*>(buf), n, off);
}

int64_t lseek(int fd, int64_t off, int whence) {
    FdRef f = table().get(fd);
    if (!f) return -kEBADF;
    if (f->kind == Kind::Device) return 0;
    if (f->kind != Kind::File) return -kESPIPE;
    if (!f->overlapped) {
        LARGE_INTEGER d, r;
        d.QuadPart = off;
        if (!SetFilePointerEx(f->h, d, &r, DWORD(whence))) return fail();
        return r.QuadPart;
    }
    std::lock_guard g(f->m);
    int64_t base = 0;
    if (whence == 1) {
        base = f->pos;
    } else if (whence == 2) {
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(f->h, &sz)) return fail();
        base = sz.QuadPart;
    } else if (whence != 0) {
        return -kEINVAL;
    }
    if (base + off < 0) return -kEINVAL;
    f->pos = base + off;
    return f->pos;
}

int ftruncate(int fd, int64_t len) {
    FdRef f = table().get(fd);
    if (!f || f->kind != Kind::File) return -kEBADF;
    if (!f->writable) return -kEINVAL;
    FILE_END_OF_FILE_INFO e;
    e.EndOfFile.QuadPart = len;
    return SetFileInformationByHandle(f->h, FileEndOfFileInfo, &e, sizeof e) ? 0 : fail();
}

int fsync(int fd) {
    FdRef f = table().get(fd);
    if (!f) return -kEBADF;
    if (f->kind == Kind::File && f->writable) FlushFileBuffers(f->h);
    return 0;
}

int fstat(int fd, FileStat* st) {
    FdRef f = table().get(fd);
    if (!f) return -kEBADF;
    switch (f->kind) {
    case Kind::File: return stat_handle(f->h, st);
    case Kind::Device: device_stat(f->dev_path.empty() ? "/dev/tty" : f->dev_path, st); return 0;
    case Kind::Console:
        device_stat("/dev/tty", st);
        st->mode = kS_IFCHR | 0620;
        return 0;
    case Kind::HostPipe:
    case Kind::Pipe:
        *st = FileStat{};
        st->mode = (f->socket ? kS_IFSOCK : kS_IFIFO) | 0600;
        st->nlink = 1;
        st->blksize = 4096;
        st->ino = uint64_t(reinterpret_cast<uintptr_t>(f.get()));
        if (f->kind == Kind::Pipe && f->in) {
            std::lock_guard g(g_pipe_mutex);
            st->size = int64_t(f->in->buf.size());
        }
        return 0;
    }
    return -kEBADF;
}

int stat(const std::string& path, FileStat* st) {
    if (device(path) != Dev::None) return device_stat(path, st), 0;
    return stat_path(wpath(path), st);
}

int lstat(const std::string& path, FileStat* st) { return stat(path, st); }

int readlink(const std::string& path, std::string* target) {
    std::wstring w = wpath(path);
    DWORD a = GetFileAttributesW(w.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return fail();
    auto t = (a & FILE_ATTRIBUTE_SYSTEM) ? read_link(w) : std::nullopt;
    if (!t) return -kEINVAL;
    *target = std::move(*t);
    return 0;
}

int symlink(const std::string& target, const std::string& path) {
    if (target.size() > size_t(kMaxLink)) return -kENAMETOOLONG;
    std::wstring w = wpath(path);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_SYSTEM, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail();
    std::string data = kLinkMagic + target;
    DWORD done = 0;
    BOOL ok = WriteFile(h, data.data(), DWORD(data.size()), &done, nullptr);
    CloseHandle(h);
    if (!ok || done != data.size()) {
        DeleteFileW(w.c_str());
        return -kEIO;
    }
    return 0;
}

int link(const std::string& from, const std::string& to) {
    return CreateHardLinkW(wpath(to).c_str(), wpath(from).c_str(), nullptr) ? 0 : fail();
}

// Deletes with POSIX semantics (the name goes now, open handles keep the data).
int unlink(const std::string& path) {
    std::wstring w = wpath(path);
    DWORD a = GetFileAttributesW(w.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return fail();
    if (a & FILE_ATTRIBUTE_DIRECTORY) return -kEPERM;
    HANDLE h = CreateFileW(w.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        FILE_DISPOSITION_INFO_EX d{};
        d.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS |
                  FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
        BOOL ok = SetFileInformationByHandle(h, FileDispositionInfoEx, &d, sizeof d);
        CloseHandle(h);
        if (ok) return 0;
    }
    if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(w.c_str(), a & ~DWORD(FILE_ATTRIBUTE_READONLY));
    return DeleteFileW(w.c_str()) ? 0 : fail();
}

int rmdir(const std::string& path) {
    std::wstring w = wpath(path);
    if (RemoveDirectoryW(w.c_str())) return 0;
    DWORD e = GetLastError();
    if (e == ERROR_DIRECTORY) return -kENOTDIR;
    return -darwin_errno(e);
}

int mkdir(const std::string& path, uint32_t) { return CreateDirectoryW(wpath(path).c_str(), nullptr) ? 0 : fail(); }

int rename(const std::string& from, const std::string& to) {
    std::wstring wf = wpath(from), wt = wpath(to);
    HANDLE h = CreateFileW(wf.c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail();
    std::wstring nt = L"\\??\\" + wt.substr(4);     // the NT form of \\?\ paths
    std::vector<uint8_t> buf(sizeof(FILE_RENAME_INFO) + nt.size() * sizeof(wchar_t));
    auto* ri = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
    ri->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    ri->RootDirectory = nullptr;
    ri->FileNameLength = DWORD(nt.size() * sizeof(wchar_t));
    std::memcpy(ri->FileName, nt.data(), nt.size() * sizeof(wchar_t));
    BOOL ok = SetFileInformationByHandle(h, FileRenameInfoEx, ri, DWORD(buf.size()));
    CloseHandle(h);
    if (ok) return 0;
    if (MoveFileExW(wf.c_str(), wt.c_str(), MOVEFILE_REPLACE_EXISTING)) return 0;
    return fail();
}

int chmod(const std::string& path, uint32_t) {
    return GetFileAttributesW(wpath(path).c_str()) == INVALID_FILE_ATTRIBUTES ? fail() : 0;
}

int truncate(const std::string& path, int64_t len) {
    HANDLE h = CreateFileW(wpath(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail();
    FILE_END_OF_FILE_INFO e;
    e.EndOfFile.QuadPart = len;
    BOOL ok = SetFileInformationByHandle(h, FileEndOfFileInfo, &e, sizeof e);
    CloseHandle(h);
    return ok ? 0 : fail();
}

int utimes(const std::string& path, int64_t atime_ns, int64_t mtime_ns) {
    HANDLE h = CreateFileW(wpath(path).c_str(), FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail();
    FILETIME a = filetime_of(atime_ns), m = filetime_of(mtime_ns);
    BOOL ok = SetFileTime(h, nullptr, &a, &m);
    CloseHandle(h);
    return ok ? 0 : fail();
}

// Data, attributes (so symlink files stay symlinks), times and streams (xattrs).
int copy_file(const std::string& from, const std::string& to) {
    std::wstring wt = wpath(to);
    DWORD a = GetFileAttributesW(wt.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM)))
        SetFileAttributesW(wt.c_str(), FILE_ATTRIBUTE_NORMAL);
    return CopyFileW(wpath(from).c_str(), wt.c_str(), FALSE) ? 0 : fail();
}

int list_dir(const std::string& path, std::vector<std::string>* names) {
    std::wstring w = wpath(path);
    if (w.back() != L'\\') w += L'\\';
    w += L'*';
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileExW(w.c_str(), FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) return 0;
        if (e == ERROR_DIRECTORY || e == ERROR_PATH_NOT_FOUND) {
            DWORD a = GetFileAttributesW(wpath(path).c_str());
            if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) return -kENOTDIR;
        }
        return -darwin_errno(e);
    }
    do {
        if (!std::wcscmp(d.cFileName, L".") || !std::wcscmp(d.cFileName, L"..")) continue;
        names->push_back(unescape_name(d.cFileName, std::wcslen(d.cFileName)));
    } while (FindNextFileW(h, &d));
    FindClose(h);
    return 0;
}

bool exists(const std::string& path) {
    if (device(path) != Dev::None) return true;
    return GetFileAttributesW(wpath(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool is_dir(const std::string& path) {
    DWORD a = GetFileAttributesW(wpath(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

int mkdirs(const std::string& path) {
    if (path.empty() || is_dir(path)) return 0;
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0)
        if (int r = mkdirs(path.substr(0, slash)); r < 0) return r;
    if (!CreateDirectoryW(wpath(path).c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return fail();
    return 0;
}

int read_file(const std::string& path, std::vector<uint8_t>* data) {
    HANDLE h = CreateFileW(wpath(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail();
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz)) {
        int e = fail();
        CloseHandle(h);
        return e;
    }
    data->resize(size_t(sz.QuadPart));
    size_t got = 0;
    while (got < data->size()) {
        DWORD n = 0;
        if (!ReadFile(h, data->data() + got, DWORD(std::min<size_t>(data->size() - got, 1 << 30)), &n, nullptr) || !n)
            break;
        got += n;
    }
    data->resize(got);
    CloseHandle(h);
    return 0;
}

int write_file(const std::string& path, std::span<const uint8_t> data) {
    HANDLE h = CreateFileW(wpath(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail();
    size_t done = 0;
    while (done < data.size()) {
        DWORD n = 0;
        if (!WriteFile(h, data.data() + done, DWORD(std::min<size_t>(data.size() - done, 1 << 30)), &n, nullptr) || !n)
            break;
        done += n;
    }
    CloseHandle(h);
    return done == data.size() ? 0 : -kEIO;
}

// ---- extended attributes: alternate data streams ----------------------------------

namespace {
const std::wstring kStreamPrefix = L":champagne.xattr.";

std::wstring stream(const std::string& path, const std::string& name) {
    return wpath(path) + kStreamPrefix + escape_name(name);
}

int no_attr(const std::string& path) {
    DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME)
        return GetFileAttributesW(wpath(path).c_str()) == INVALID_FILE_ATTRIBUTES ? -kENOENT : -kENOATTR;
    return -darwin_errno(e);
}
}  // namespace

int64_t getxattr(const std::string& path, const std::string& name, std::vector<uint8_t>* value) {
    HANDLE h = CreateFileW(stream(path, name).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return no_attr(path);
    LARGE_INTEGER sz;
    GetFileSizeEx(h, &sz);
    value->resize(size_t(sz.QuadPart));
    DWORD n = 0;
    BOOL ok = value->empty() || ReadFile(h, value->data(), DWORD(value->size()), &n, nullptr);
    CloseHandle(h);
    if (!ok) return -kEIO;
    value->resize(n);
    return int64_t(n);
}

int setxattr(const std::string& path, const std::string& name, std::span<const uint8_t> value) {
    HANDLE h = CreateFileW(stream(path, name).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           CREATE_ALWAYS, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail();
    DWORD n = 0;
    BOOL ok = value.empty() || WriteFile(h, value.data(), DWORD(value.size()), &n, nullptr);
    CloseHandle(h);
    return ok && n == value.size() ? 0 : -kEIO;
}

int removexattr(const std::string& path, const std::string& name) {
    return DeleteFileW(stream(path, name).c_str()) ? 0 : no_attr(path);
}

int listxattr(const std::string& path, std::vector<std::string>* names) {
    std::wstring w = wpath(path);
    WIN32_FIND_STREAM_DATA d;
    HANDLE h = FindFirstStreamW(w.c_str(), FindStreamInfoStandard, &d, 0);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_HANDLE_EOF) return 0;
        return fail();
    }
    do {
        std::wstring s = d.cStreamName;                 // ":name:$DATA"
        if (s.rfind(kStreamPrefix, 0) != 0) continue;
        size_t end = s.rfind(L':');
        if (end == std::wstring::npos || end < kStreamPrefix.size()) continue;
        names->push_back(unescape_name(s.data() + kStreamPrefix.size(), end - kStreamPrefix.size()));
    } while (FindNextStreamW(h, &d));
    FindClose(h);
    return 0;
}

std::string fd_path(int fd) {
    FdRef f = table().get(fd);
    if (!f) return "";
    if (f->kind == Kind::Device) return f->dev_path;
    if (f->kind != Kind::File) return "";
    wchar_t buf[32768];
    DWORD n = GetFinalPathNameByHandleW(f->h, buf, DWORD(std::size(buf)), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n || n >= std::size(buf)) return "";
    return host_path(std::wstring(buf, n));
}

int pipe(int fds[2]) {
    auto p = std::make_shared<Pipe>();
    p->readers = p->writers = 1;
    auto r = std::make_shared<Fd>(), w = std::make_shared<Fd>();
    r->kind = w->kind = Kind::Pipe;
    r->in = p;
    r->writable = false;
    w->out = p;
    w->readable = false;
    fds[0] = table().add(r);
    fds[1] = table().add(w);
    return 0;
}

int socketpair(int fds[2]) {
    auto a = std::make_shared<Pipe>(), b = std::make_shared<Pipe>();
    a->readers = a->writers = b->readers = b->writers = 1;
    auto x = std::make_shared<Fd>(), y = std::make_shared<Fd>();
    x->kind = y->kind = Kind::Pipe;
    x->socket = y->socket = true;
    x->in = a;
    x->out = b;
    y->in = b;
    y->out = a;
    fds[0] = table().add(x);
    fds[1] = table().add(y);
    return 0;
}

int set_nonblocking(int fd, bool on) {
    FdRef f = table().get(fd);
    if (!f) return -kEBADF;
    f->nonblock = on;
    return 0;
}

bool isatty(int fd) {
    FdRef f = table().get(fd);
    return f && (f->kind == Kind::Console || (f->kind == Kind::Device && f->dev == Dev::Tty));
}

bool terminal_size(int fd, uint16_t* rows, uint16_t* cols) {
    if (!isatty(fd)) return false;
    CONSOLE_SCREEN_BUFFER_INFO i;
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetConsoleScreenBufferInfo(h, &i)) return false;
    *rows = uint16_t(i.srWindow.Bottom - i.srWindow.Top + 1);
    *cols = uint16_t(i.srWindow.Right - i.srWindow.Left + 1);
    return true;
}

}  // namespace fs

// ---- waiting for descriptors ----------------------------------------------------------

namespace {

// Fills in readiness; true if the entry needs the host polled (console, host pipe).
bool ready(PollFd& p) {
    p.readable = p.writable = p.hangup = false;
    FdRef f = table().get(p.fd);
    if (!f) {
        p.hangup = true;
        return false;
    }
    switch (f->kind) {
    case Kind::File:
    case Kind::Device:
        if (f->dev == Dev::Tty) {
            PollFd in{0, p.want_read, false};
            bool host = p.want_read && ready(in);
            p.readable = in.readable;
            p.writable = p.want_write;
            return host;
        }
        p.readable = p.want_read;
        p.writable = p.want_write;
        return false;
    case Kind::Console:
        p.writable = p.want_write;
        if (p.want_read) p.readable = !f->pending.empty() || console_input_ready(f->h);
        return p.want_read;
    case Kind::HostPipe: {
        p.writable = p.want_write;
        if (!p.want_read) return false;
        DWORD avail = 0;
        if (!PeekNamedPipe(f->h, nullptr, 0, nullptr, &avail, nullptr)) {
            p.readable = p.hangup = true;
            return false;
        }
        p.readable = avail > 0;
        return true;
    }
    case Kind::Pipe: {
        std::lock_guard g(g_pipe_mutex);
        if (f->in && p.want_read) {
            p.readable = !f->in->buf.empty() || f->in->writers == 0;
            if (f->in->writers == 0) p.hangup = true;
        }
        if (f->out && p.want_write) {
            p.writable = f->out->readers == 0 || f->out->buf.size() < Pipe::kCapacity;
            if (f->out->readers == 0) p.hangup = true;
        }
        return false;
    }
    }
    return false;
}

}  // namespace

int poll(std::span<PollFd> fds, int64_t timeout_ns) {
    uint64_t deadline = timeout_ns < 0 ? UINT64_MAX : monotonic_ns() + uint64_t(timeout_ns);
    for (;;) {
        int n = 0;
        bool host = false;
        for (auto& p : fds) {
            host |= ready(p);
            if (p.readable || p.writable || p.hangup) n++;
        }
        if (n) return n;
        uint64_t now = monotonic_ns();
        if (now >= deadline) return 0;
        uint64_t wait_ns = deadline - now;
        if (host) wait_ns = std::min<uint64_t>(wait_ns, 10000000);    // the console and host pipes are polled
        if (wait_ns == UINT64_MAX) {
            WaitForSingleObject(pipe_event(), INFINITE);
        } else if (HANDLE timer = wait_timer()) {
            // a millisecond wait lasts a whole 15.6 ms tick by default; this timer doesn't
            LARGE_INTEGER due;
            due.QuadPart = -int64_t(std::min<uint64_t>(wait_ns / 100, uint64_t(INT64_MAX))) - 1;   // relative, 100 ns units
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            HANDLE hs[2] = {pipe_event(), timer};
            WaitForMultipleObjects(2, hs, FALSE, INFINITE);
            CancelWaitableTimer(timer);
        } else {
            WaitForSingleObject(pipe_event(), DWORD(std::min<uint64_t>((wait_ns + 999999) / 1000000, 0xFFFFFFFE)));
        }
    }
}

// ---- process --------------------------------------------------------------

std::string getenv(const char* name) {
    std::wstring w = widen(name);
    DWORD n = GetEnvironmentVariableW(w.c_str(), nullptr, 0);
    if (!n) return "";
    std::wstring v(n, L'\0');
    n = GetEnvironmentVariableW(w.c_str(), v.data(), n);
    v.resize(n);
    return narrow(v);
}

namespace {
std::string slashed(std::string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    while (s.size() > 3 && s.back() == '/') s.pop_back();
    return s;
}
}  // namespace

std::string home_dir() { return slashed(getenv("USERPROFILE")); }

std::string temp_dir() {
    wchar_t buf[MAX_PATH + 1];
    DWORD n = GetTempPathW(DWORD(std::size(buf)), buf);
    return n ? slashed(narrow(buf, n)) : "C:/Windows/Temp";
}

std::string timezone_name() {
    std::string tz = getenv("TZ");
    if (!tz.empty() && tz.find('/') != std::string::npos) return tz;
    DYNAMIC_TIME_ZONE_INFORMATION d;
    if (GetDynamicTimeZoneInformation(&d) == TIME_ZONE_ID_INVALID) return "";
    static const std::pair<const wchar_t*, const char*> zones[] = {
        {L"China Standard Time", "Asia/Shanghai"},
        {L"Taipei Standard Time", "Asia/Taipei"},
        {L"Tokyo Standard Time", "Asia/Tokyo"},
        {L"Korea Standard Time", "Asia/Seoul"},
        {L"Singapore Standard Time", "Asia/Singapore"},
        {L"India Standard Time", "Asia/Kolkata"},
        {L"AUS Eastern Standard Time", "Australia/Sydney"},
        {L"New Zealand Standard Time", "Pacific/Auckland"},
        {L"Pacific Standard Time", "America/Los_Angeles"},
        {L"Mountain Standard Time", "America/Denver"},
        {L"US Mountain Standard Time", "America/Phoenix"},
        {L"Central Standard Time", "America/Chicago"},
        {L"Eastern Standard Time", "America/New_York"},
        {L"Alaskan Standard Time", "America/Anchorage"},
        {L"Hawaiian Standard Time", "Pacific/Honolulu"},
        {L"Atlantic Standard Time", "America/Halifax"},
        {L"E. South America Standard Time", "America/Sao_Paulo"},
        {L"GMT Standard Time", "Europe/London"},
        {L"Greenwich Standard Time", "Atlantic/Reykjavik"},
        {L"W. Europe Standard Time", "Europe/Berlin"},
        {L"Romance Standard Time", "Europe/Paris"},
        {L"Central Europe Standard Time", "Europe/Budapest"},
        {L"Central European Standard Time", "Europe/Warsaw"},
        {L"E. Europe Standard Time", "Europe/Chisinau"},
        {L"FLE Standard Time", "Europe/Kiev"},
        {L"GTB Standard Time", "Europe/Bucharest"},
        {L"Russian Standard Time", "Europe/Moscow"},
        {L"Israel Standard Time", "Asia/Jerusalem"},
        {L"Arabian Standard Time", "Asia/Dubai"},
        {L"UTC", "UTC"},
        {L"Coordinated Universal Time", "UTC"},
    };
    for (auto& [win, iana] : zones)
        if (!std::wcscmp(d.TimeZoneKeyName, win)) return iana;
    return "";
}

std::string executable_path() {
    std::wstring buf(32768, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size()));
    buf.resize(n);
    return slashed(narrow(buf));
}

}  // namespace champagne::host
