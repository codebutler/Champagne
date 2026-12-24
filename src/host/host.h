// The host layer: everything that needs the host operating system.
//
// Only src/host/* and src/cpu/native/* include platform headers. Errors are
// reported as negative Darwin errno values (core/abi/errno.h), translated
// from the host's own on non-Darwin hosts. Threads, mutexes and condition
// variables come from the C++ standard library.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace champagne::host {

// ---- memory ---------------------------------------------------------------

size_t page_size();

// Zeroed, readable and writable host memory, aligned to the host page size.
// Returns nullptr when the host is out of memory.
uint8_t* allocate(size_t size);
void release(uint8_t* p, size_t size);

// Memory that can be mapped by several guest address spaces. Under emulation
// every guest mapping aliases the one host mapping; a native backend maps
// the handle at each guest address instead.
class SharedMemory {
public:
    static SharedMemory create(size_t size);
    SharedMemory() = default;
    SharedMemory(SharedMemory&&) noexcept;
    SharedMemory& operator=(SharedMemory&&) noexcept;
    SharedMemory(const SharedMemory&) = delete;
    ~SharedMemory();

    uint8_t* data() const { return data_; }
    size_t size() const { return size_; }
    explicit operator bool() const { return data_ != nullptr; }

private:
    uint8_t* data_ = nullptr;
    size_t size_ = 0;
    intptr_t handle_ = -1;
};

// ---- time -----------------------------------------------------------------

uint64_t monotonic_ns();
// CPU time used by the calling thread, ns (user + system). Under Node: the
// main thread's (the process's on Node versions without threadCpuUsage);
// in a browser, elapsed time.
uint64_t thread_cpu_ns();
struct RealTime {
    int64_t sec;
    int64_t nsec;
};
RealTime realtime();

// ---- files ----------------------------------------------------------------
//
// Host paths are absolute host paths (the VFS maps guest paths onto them).
// Flags and modes use Darwin's values.

struct FileStat {
    uint64_t dev = 0;
    uint64_t ino = 0;
    uint32_t mode = 0;          // Darwin S_IF* | permission bits
    uint32_t nlink = 0;
    uint32_t uid = 0, gid = 0;
    uint64_t rdev = 0;
    int64_t size = 0;
    int64_t blocks = 0;
    int32_t blksize = 4096;
    uint32_t flags = 0;         // BSD file flags (UF_*), 0 where the host has none
    int64_t atime_ns = 0, mtime_ns = 0, ctime_ns = 0, birthtime_ns = 0;
};

namespace fs {

int open(const std::string& path, uint32_t flags, uint32_t mode);   // fd or -errno
int close(int fd);
int64_t read(int fd, void* buf, size_t n);
int64_t write(int fd, const void* buf, size_t n);
int64_t pread(int fd, void* buf, size_t n, int64_t off);
int64_t pwrite(int fd, const void* buf, size_t n, int64_t off);
int64_t lseek(int fd, int64_t off, int whence);
int ftruncate(int fd, int64_t len);
int fsync(int fd);
int fstat(int fd, FileStat* st);
int stat(const std::string& path, FileStat* st);
int lstat(const std::string& path, FileStat* st);
int readlink(const std::string& path, std::string* target);
int symlink(const std::string& target, const std::string& path);
int link(const std::string& from, const std::string& to);
int unlink(const std::string& path);
int rmdir(const std::string& path);
int mkdir(const std::string& path, uint32_t mode);
int rename(const std::string& from, const std::string& to);
int chmod(const std::string& path, uint32_t mode);
int truncate(const std::string& path, int64_t len);
int utimes(const std::string& path, int64_t atime_ns, int64_t mtime_ns);
// Data, mode, times, xattrs. A copy that fails leaves nothing at `to`.
int copy_file(const std::string& from, const std::string& to);
int list_dir(const std::string& path, std::vector<std::string>* names);
bool exists(const std::string& path);                              // lstat succeeds
bool is_dir(const std::string& path);                              // follows links
int mkdirs(const std::string& path);                               // mkdir -p
int read_file(const std::string& path, std::vector<uint8_t>* data);
int write_file(const std::string& path, std::span<const uint8_t> data);

// Extended attributes, without following a final symlink. -ENOATTR if absent.
int64_t getxattr(const std::string& path, const std::string& name, std::vector<uint8_t>* value);
int setxattr(const std::string& path, const std::string& name, std::span<const uint8_t> value);
int removexattr(const std::string& path, const std::string& name);
int listxattr(const std::string& path, std::vector<std::string>* names);

// The path an open descriptor refers to ("" if unknown).
std::string fd_path(int fd);

int pipe(int fds[2]);
int socketpair(int fds[2]);
int set_nonblocking(int fd, bool on);
bool isatty(int fd);
bool terminal_size(int fd, uint16_t* rows, uint16_t* cols);

}  // namespace fs

// ---- volumes --------------------------------------------------------------
//
// A file tree the embedder supplies, which the guest sees as one disk at
// /Volumes/<name> (docs/volumes.md). Paths are the volume's own: "/" is its
// root, "/a/b" a file in directory a. Every call returns 0 (or a count) or a
// negative Darwin errno; the embedder decides what may be written and says
// so with -EROFS or -EACCES. Calls come from the kernel's thread only.

struct VolumeStat {
    // Stable: the same file keeps its id across renames and edits, the
    // guest's or anyone else's, and across sessions. Not reused for another
    // file while this one exists.
    uint64_t id = 0;
    uint32_t mode = 0;          // S_IFREG or S_IFDIR | permission bits (Darwin values)
    uint32_t flags = 0;         // BSD file flags (UF_HIDDEN, ...)
    int64_t size = 0;
    int64_t atime_ns = 0, mtime_ns = 0, ctime_ns = 0, birthtime_ns = 0;     // since 1970
};

struct VolumeEntry {
    std::string name;
    VolumeStat st;
};

struct VolumeInfo {
    std::string name;           // the disk's name; the guest sees /Volumes/<name>
    bool read_only = false;     // shown as a locked disk (writes still ask the volume)
    uint64_t total_bytes = 0, free_bytes = 0;   // 0: unknown
};

class Volume {
public:
    virtual ~Volume() = default;

    virtual VolumeInfo info() = 0;
    virtual int stat(const std::string& path, VolumeStat* st) = 0;
    // Entries of a directory, without "." and "..".
    virtual int list(const std::string& dir, std::vector<VolumeEntry>* entries) = 0;

    // The guest opens an existing file (for writing when `write`), or asks
    // whether it may write it: the volume may refuse with -EROFS or
    // -EACCES. The kernel holds nothing open; reads and writes name the file.
    virtual int open(const std::string& path, bool write) = 0;
    virtual int64_t read(const std::string& path, int64_t offset, void* buf, size_t n) = 0;
    virtual int64_t write(const std::string& path, int64_t offset, const void* buf, size_t n) = 0;
    virtual int truncate(const std::string& path, int64_t size) = 0;
    virtual int set_times(const std::string& path, int64_t atime_ns, int64_t mtime_ns) = 0;
    // fsync: returns once everything written to the file is where a power
    // cut can't take it, or says why it isn't. A volume whose writes are
    // that safe already, or that can't tell, keeps this one.
    virtual int sync(const std::string& path) { return 0; }

    // A new empty file (-EEXIST if `path` exists), or a new directory.
    virtual int create(const std::string& path, uint32_t mode) = 0;
    virtual int mkdir(const std::string& path, uint32_t mode) = 0;
    virtual int remove(const std::string& path) = 0;        // a file
    virtual int rmdir(const std::string& path) = 0;         // an empty directory
    // Moves `from` to `to` in one step. Over an existing file the file at
    // `to` keeps that file's id: a safe save (write a copy, rename it over
    // the original) leaves the original's identity in place.
    virtual int rename(const std::string& from, const std::string& to) = 0;
    // Swaps the contents (data and extended attributes) of two files in
    // one step; each path keeps its id (exchangedata).
    virtual int exchange(const std::string& a, const std::string& b) = 0;

    // Extended attributes (com.apple.FinderInfo, com.apple.ResourceFork,
    // ...). -ENOATTR when absent.
    virtual int getxattr(const std::string& path, const std::string& name, std::vector<uint8_t>* value) = 0;
    virtual int setxattr(const std::string& path, const std::string& name, std::span<const uint8_t> value) = 0;
    virtual int listxattr(const std::string& path, std::vector<std::string>* names) = 0;
    virtual int removexattr(const std::string& path, const std::string& name) = 0;

    // The path of the file with id `id`, wherever it has moved (FSRefs and
    // /.vol paths name files by id). -ENOENT if no file has it.
    virtual int path_of(uint64_t id, std::string* path) = 0;

    // ---- changes made by others (docs/volumes.md#changes-made-by-others) ----
    // The directories the guest lists or watches now, each time the set
    // changes: changes in them matter most. A hint: a volume may report
    // changes anywhere.
    virtual void watch(const std::vector<std::string>& dirs) {}
    // Paths of entries someone other than the guest created, removed or
    // changed since the last call ("/" when it can't tell which). Called on
    // the kernel's thread about twice a second while the volume is mounted.
    virtual std::vector<std::string> changes() { return {}; }
};

// A host directory as a volume. File ids are the host's inode numbers; a
// rename over a file or an exchange swaps the two inodes' ids, recorded in
// `state` (a host file; "" keeps them in memory) so they last across
// sessions. Extended attributes are the host's, or, where it has none,
// AppleDouble files ("._name") beside the files, as macOS keeps them on
// such disks. Symbolic links in it are neither followed nor shown. Changes
// made by others are found by comparing the watched directories' listings
// at each changes() call. nullptr if `dir` is not a directory.
std::shared_ptr<Volume> directory_volume(const std::string& name, const std::string& dir, bool read_only,
                                         const std::string& state);

// Volumes the embedder supplies itself (a browser page: docs/volumes.md).
std::vector<std::shared_ptr<Volume>> embedder_volumes();

// ---- waiting for host file descriptors --------------------------------------

struct PollFd {
    int fd;
    bool want_read, want_write;
    bool readable = false, writable = false, hangup = false;
};
// Waits up to timeout_ns (-1: forever) for any entry to become ready.
// Returns the number of ready entries, or -errno.
int poll(std::span<PollFd> fds, int64_t timeout_ns);

// ---- images ---------------------------------------------------------------

// Writes 8-bit RGB pixels (rows top to bottom) as a PNG. Returns -errno.
int write_png(const std::string& path, int width, int height, std::span<const uint8_t> rgb);

// ---- display --------------------------------------------------------------
//
// Guest windows shown as host windows. Updates come from the emulation
// thread; input callbacks run on the UI thread (receivers hop threads).

struct WindowUpdate {
    int x = 0, y = 0, width = 0, height = 0;    // guest display coordinates, top-left origin
    int level = 0;
    bool visible = false;
    bool has_frame = false;                     // a new frame: big-endian ARGB words, `rowbytes` per row
    std::vector<uint8_t> frame;
    uint32_t rowbytes = 0;
    int frame_width = 0, frame_height = 0;      // the frame's own size (the window may differ)
    bool frame_alpha = false;                   // the first byte of each pixel is (premultiplied) alpha
    float alpha = 1;                            // the whole window's alpha
    // The shadow the guest asked for: Gaussian standard deviation and density
    // (0: none), offset in guest pixels (y down).
    float shadow_std = 0, shadow_density = 0;
    int shadow_dx = 0, shadow_dy = 0;
    int restack = 0;                            // 1: to the front, -1: to the back
    bool minimized = false;                     // not visible: in the Dock (the host shows it minimized)
};

class Display {
public:
    virtual ~Display() = default;
    // Thread-safe.
    virtual void update(uint32_t id, WindowUpdate u) = 0;
    virtual void close(uint32_t id) = 0;
    // The guest display's size in points: the host screen.
    virtual std::pair<int, int> size() const = 0;

    // Where host input goes, in guest display coordinates. etype is a
    // CGEventType (1 down, 2 up, 5 moved, 6 dragged); flags are CGEventFlags.
    struct Input {
        std::function<void(int etype, double gx, double gy, int clicks, uint32_t flags)> mouse;
        std::function<void(int keycode, uint32_t ch, bool down, uint32_t flags)> key;
        // Scrolling: deltas in lines (positive: up / left) and in pixels.
        std::function<void(double gx, double gy, double dy, double dx, double py, double px, bool continuous)> scroll;
        // The host asks to end the session (its window or tab is closing).
        std::function<void()> end;
        // The host asks for a minimized window back (its own restore).
        std::function<void(uint32_t id)> restore;
        // The host brought a window to the front past the guest (its taskbar).
        std::function<void(uint32_t id)> front;
        // The user may be about to paste, and the host is getting the text of
        // its clipboard; then the text (UTF-8), "" if there is none, or
        // nothing if the guest copied something meanwhile. Not set: none is
        // wanted.
        std::function<void()> paste_coming;
        std::function<void(std::optional<std::string> text)> paste;
    };
    // Thread-safe. Once it returns, the previous handlers are never called
    // again (set_input({}) before destroying what they point to).
    void set_input(Input in) {
        std::lock_guard g(input_mutex_);
        input_ = std::move(in);
    }

    // The guest copies something: the host's clipboard is the guest's from here
    // on, where the display can do that, and nothing from before is pasted any
    // more. `copied` follows with what it is: a text (UTF-8), or none if it is
    // something else. Thread-safe.
    virtual void copying() {}
    virtual void copied(std::optional<std::string>) {}

    // Runs the host UI on this thread (the main thread) while `work` runs on
    // another; returns work's result once it finishes. A host without threads
    // runs `work` on this thread.
    virtual int run(std::function<int()> work) = 0;

    // Called on the kernel's thread often (every poll, and after each idle
    // wait): a host whose input can't arrive on a thread of its own (a
    // browser worker blocked in the kernel loop) delivers it from here.
    virtual void pump() {}

protected:
    // Calls f(input) under the input lock (from the UI thread).
    template <class F>
    void with_input(F&& f) {
        std::lock_guard g(input_mutex_);
        f(input_);
    }

private:
    std::mutex input_mutex_;
    Input input_;
};

struct DisplayOptions {
    std::string name;                   // the program's, where the host shows one
    std::string app_id;                 // the host's id for it (its desktop entry), where hosts have those
};
// The host's display, or nullptr when this host has none.
std::unique_ptr<Display> create_display(const DisplayOptions& options);

// ---- process --------------------------------------------------------------

std::string getenv(const char* name);
// The host's time zone as a tz database name ("America/New_York"), or "".
std::string timezone_name();
std::string home_dir();
// A directory for temporary files, without a trailing slash.
std::string temp_dir();
std::string executable_path();

#ifdef CHAMPAGNE_ATTRIBUTION
// ---- attribution probes (-DCHAMPAGNE_ATTRIBUTION=ON; tools/attribution) ----

namespace attribution {
// With CHAMPAGNE_METRICS set, prints "METRIC label cpu clock idle_cpu
// idle_wall": process CPU, a profiler-aligned clock, and the CPU and
// elapsed time spent so far in the scheduler's idle wait (seconds).
void mark(const char* label);
// Calls `report(label)` after every mark that is printed.
void on_mark(void (*report)(const char* label));
// Holds the calling thread for `milliseconds` (a host stall on purpose).
void pause(long milliseconds);
// Times the scheduler's idle wait for mark() while it lives.
class IdleSample {
public:
    IdleSample();
    ~IdleSample();

private:
    double cpu_ = 0, wall_ = 0;
};
}  // namespace attribution
#endif

}  // namespace champagne::host
