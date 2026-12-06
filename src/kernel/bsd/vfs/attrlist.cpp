// getattrlist(2), fgetattrlist and getdirentriesattr(2), answered as HFS+
// on 10.6 would. Attributes are packed in bit order, each 4-byte aligned;
// variable-length ones are attrreference_t {offset from the reference,
// length} with the data after the fixed part.
//
// 10.6 added ATTR_CMN_RETURNED_ATTRS: an attribute_set_t of what was
// actually returned, first after the length word. Ignoring it shifts every
// other attribute by 20 bytes (every font then fails to load).
#include <algorithm>
#include <format>
#include <functional>

#include "core/abi/bsd.h"
#include "core/log.h"
#include "core/util/bytes.h"
#include "kernel/bsd/fd/stat.h"
#include "kernel/bsd/syscall.h"
#include "kernel/bsd/vfs/vfs.h"

namespace champagne::kernel::bsd {

using namespace champagne::abi;

namespace {

constexpr uint32_t ATTR_CMN_RETURNED_ATTRS = 0x80000000;
constexpr uint32_t kSupportedCommon = 0x0FE7FFFF;

struct Packer {
    // A fixed part with references into a variable part.
    struct Item {
        std::vector<uint8_t> fixed;
        bool is_ref = false;
        std::vector<uint8_t> ref;
    };
    std::vector<Item> items;

    void add(std::vector<uint8_t> b) { items.push_back({std::move(b), false, {}}); }
    void u32(uint32_t v) {
        Writer w;
        w.u32(v);
        add(w.buf);
    }
    void u64(uint64_t v) {
        Writer w;
        w.u64(v);
        add(w.buf);
    }
    void ts(int64_t ns) {
        Writer w;
        w.i64(ns / 1000000000).i64(ns % 1000000000);
        add(w.buf);
    }
    void zeros(size_t n) { add(std::vector<uint8_t>(n)); }
    void ref(const std::string& s, bool nul = true) {
        std::vector<uint8_t> d(s.begin(), s.end());
        if (nul) d.push_back(0);
        items.push_back({{}, true, std::move(d)});
    }

    std::vector<uint8_t> finish() const {
        size_t fixed_len = 0;
        for (auto& i : items) fixed_len += i.is_ref ? 8 : i.fixed.size();
        Writer out, var;
        for (auto& i : items) {
            if (i.is_ref) {
                size_t here = 4 + out.size();               // +4: the leading length word
                size_t there = 4 + fixed_len + var.size();
                out.i32(int32_t(there - here)).u32(uint32_t(i.ref.size()));
                var.bytes(i.ref).align(4);
            } else {
                out.bytes(i.fixed);
            }
        }
        out.bytes(var.buf);
        return out.buf;
    }
};

// An attribute from the metadata store, else from the host file (attributes
// the 10.6 files came with).
std::vector<uint8_t> xattr(Sys& s, const std::string& g, const char* name) {
    std::vector<uint8_t> v;
    if (s.k.vfs().getxattr(g, name, &v) < 0) v.clear();
    return v;
}

std::vector<uint8_t> finder_info(Sys& s, const std::string& g) {
    std::vector<uint8_t> fi = xattr(s, g, "com.apple.FinderInfo");
    fi.resize(32);
    return fi;
}

uint64_t parent_id(Sys& s, const std::string& g) {
    if (g == "/" || g == s.k.vfs().fs_info(g).mount_point) return 1;      // a volume's root
    return s.k.vfs().file_id(dirname(g));
}

// The attribute data for guest path g, without the length word.
std::vector<uint8_t> pack_attrs(Sys& s, const std::string& g, const attrlist& al,
                                const std::string* name_override = nullptr) {
    host::FileStat st;
    if (int r = s.k.vfs().stat(g, &st); r < 0) throw Errno{-r};
    const uint32_t fmt = st.mode & kS_IFMT;
    const bool is_dir = fmt == kS_IFDIR;
    const FsInfo fs = s.k.vfs().fs_info(g);
    const bool is_root = g == fs.mount_point;           // of its file system
    const int32_t dev = int32_t(st.dev) ? int32_t(st.dev) : kVolumeDev;
    const uint32_t common = al.commonattr, vol = al.volattr, dirm = al.dirattr, filem = al.fileattr;
    Packer P;

    if (common & ATTR_CMN_RETURNED_ATTRS) {
        Writer w;
        w.u32((common & kSupportedCommon) | ATTR_CMN_RETURNED_ATTRS)
            .u32(vol)
            .u32(vol || !is_dir ? 0 : dirm)
            .u32(vol || is_dir ? 0 : filem)
            .u32(0);
        P.add(w.buf);
    }
    std::string name = name_override ? *name_override : is_root ? fs.name : basename(g);
    uint64_t ino = st.ino;
    uint64_t pino = (common & (0x80 | 0x4000000)) ? parent_id(s, g) : 0;
    uint32_t objtype = is_dir ? 2 : fmt == kS_IFLNK ? 5 : 1;    // VDIR, VLNK, VREG

    const std::pair<uint32_t, std::function<void()>> cmn[] = {
        {0x1, [&] { P.ref(name); }},                            // ATTR_CMN_NAME
        {0x2, [&] { P.u32(uint32_t(dev)); }},                   // DEVID
        {0x4, [&] { Writer w; w.i32(dev).i32(kFsType); P.add(w.buf); }},  // FSID
        {0x8, [&] { P.u32(objtype); }},                         // OBJTYPE
        {0x10, [&] { P.u32(16); }},                             // OBJTAG: VT_HFS
        {0x20, [&] { Writer w; w.u32(uint32_t(ino)).u32(0); P.add(w.buf); }},     // OBJID
        {0x40, [&] { Writer w; w.u32(uint32_t(ino)).u32(0); P.add(w.buf); }},     // OBJPERMANENTID
        {0x80, [&] { Writer w; w.u32(uint32_t(pino)).u32(0); P.add(w.buf); }},    // PAROBJID
        {0x100, [&] { P.u32(0); }},                             // SCRIPT: MacRoman
        {0x200, [&] { P.ts(st.birthtime_ns); }},                // CRTIME
        {0x400, [&] { P.ts(st.mtime_ns); }},                    // MODTIME
        {0x800, [&] { P.ts(st.ctime_ns); }},                    // CHGTIME
        {0x1000, [&] { P.ts(st.atime_ns); }},                   // ACCTIME
        {0x2000, [&] { P.ts(0); }},                             // BKUPTIME
        {0x4000, [&] { P.add(finder_info(s, g)); }},         // FNDRINFO
        {0x8000, [&] { P.u32(st.uid); }},                       // OWNERID
        {0x10000, [&] { P.u32(st.gid); }},                      // GRPID
        {0x20000, [&] { P.u32(st.mode); }},                     // ACCESSMASK
        {0x40000, [&] { P.u32(st.flags); }},                    // FLAGS
        {0x200000, [&] { P.u32(s.k.vfs().check_write(g) < 0 ? 5 : 7); }},     // USERACCESS: R_OK|W_OK|X_OK
        {0x400000, [&] { P.ref("", false); }},                  // EXTENDED_SECURITY
        {0x800000, [&] { P.zeros(16); }},                       // UUID
        {0x1000000, [&] { P.zeros(16); }},                      // GRPUUID
        {0x2000000, [&] { P.u64(ino); }},                       // FILEID
        {0x4000000, [&] { P.u64(pino); }},                      // PARENTID
        {0x8000000, [&] { P.ref(g); }},                         // FULLPATH (10.6)
    };
    for (auto& [bit, fn] : cmn)
        if (common & bit) fn();

    if (vol) {
        const std::pair<uint32_t, std::function<void()>> v[] = {
            {0x1, [&] { P.u32(17); }},                          // FSTYPE
            {0x2, [&] { P.u32(0x482B); }},                      // SIGNATURE 'H+'
            {0x4, [&] { P.u64(fs.total_bytes); }},              // SIZE
            {0x8, [&] { P.u64(fs.free_bytes); }},               // SPACEFREE
            {0x10, [&] { P.u64(fs.free_bytes); }},              // SPACEAVAIL
            {0x20, [&] { P.u64(4096); }},                       // MINALLOCATION
            {0x40, [&] { P.u64(4096); }},                       // ALLOCATIONCLUMP
            {0x80, [&] { P.u32(4096); }},                       // IOBLOCKSIZE
            {0x100, [&] { P.u32(500000); }},                    // OBJCOUNT
            {0x200, [&] { P.u32(400000); }},                    // FILECOUNT
            {0x400, [&] { P.u32(100000); }},                    // DIRCOUNT
            {0x800, [&] { P.u32(0xFFFFFFFF); }},                // MAXOBJCOUNT
            {0x1000, [&] { P.ref(fs.mount_point); }},           // MOUNTPOINT
            {0x2000, [&] { P.ref(fs.name); }},                  // NAME
            {0x4000, [&] { P.u32(fs.boot ? 0x5000 : mount_flags(fs)); }},   // MOUNTFLAGS
            {0x8000, [&] { P.ref(fs.boot ? "/dev/disk0s3" : fs.device); }}, // MOUNTEDDEVICE
            {0x10000, [&] { P.u64(1); }},                       // ENCODINGSUSED
            {0x20000, [&] { Writer w; w.u32(0x6E1F).u32(0x4F1B).u32(0).u32(0).u32(0xFFFFFFFF).u32(0xFFFFFFFF).u32(0).u32(0); P.add(w.buf); }},  // CAPABILITIES
            {0x40000000, [&] { Writer w; for (uint32_t x : {0x07FFFFFFu, 0xC007FFFFu, 0x7u, 0x7FFFu, 0u}) w.u32(x); for (uint32_t x : {0x07FFFFFFu, 0xC007FFFFu, 0x7u, 0x7FFFu, 0u}) w.u32(x); P.add(w.buf); }},  // ATTRIBUTES
        };
        for (auto& [bit, fn] : v)
            if (vol & bit) fn();
    }
    if (is_dir && dirm) {
        std::vector<std::string> names;
        s.k.vfs().list(g, &names);
        if (dirm & 0x1) P.u32(st.nlink);                        // LINKCOUNT
        if (dirm & 0x2) P.u32(uint32_t(names.size()));          // ENTRYCOUNT
        if (dirm & 0x4) P.u32(0);                               // MOUNTSTATUS
    }
    if (!is_dir && filem) {
        uint64_t rsrc = xattr(s, g, "com.apple.ResourceFork").size();
        uint64_t alloc = (uint64_t(st.size) + 4095) & ~4095ull;
        uint64_t ralloc = (rsrc + 4095) & ~4095ull;
        const std::pair<uint32_t, std::function<void()>> f[] = {
            {0x1, [&] { P.u32(st.nlink); }},                    // LINKCOUNT
            {0x2, [&] { P.u64(uint64_t(st.size) + rsrc); }},    // TOTALSIZE
            {0x4, [&] { P.u64(alloc + ralloc); }},              // ALLOCSIZE
            {0x8, [&] { P.u32(4096); }},                        // IOBLOCKSIZE
            {0x10, [&] { P.u32(4096); }},                       // CLUMPSIZE
            {0x20, [&] { P.u32(uint32_t(st.rdev)); }},          // DEVTYPE
            {0x40, [&] { P.u32(0); }},                          // FILETYPE
            {0x80, [&] { P.u32(rsrc ? 2 : 1); }},               // FORKCOUNT
            {0x100, [&] { P.ref("", false); }},                 // FORKLIST
            {0x200, [&] { P.u64(uint64_t(st.size)); }},         // DATALENGTH
            {0x400, [&] { P.u64(alloc); }},                     // DATAALLOCSIZE
            {0x800, [&] { P.zeros(64); }},                      // DATAEXTENTS
            {0x1000, [&] { P.u64(rsrc); }},                     // RSRCLENGTH
            {0x2000, [&] { P.u64(ralloc); }},                   // RSRCALLOCSIZE
            {0x4000, [&] { P.zeros(64); }},                     // RSRCEXTENTS
        };
        for (auto& [bit, fn] : f)
            if (filem & bit) fn();
    }
    return P.finish();
}

int64_t write_attrs(Sys& s, const std::string& g, uint64_t alist, uint64_t buf,
                    uint64_t size, uint32_t options) {
    auto al = s.mem.load<attrlist>(alist);
    auto data = pack_attrs(s, g, al);
    CHP_LOG(Attr, "getattrlist {} masks={:#x},{:#x},{:#x},{:#x} -> {} bytes (buf {})", g, al.commonattr,
            al.volattr, al.dirattr, al.fileattr, data.size() + 4, size);
    Writer full;
    full.u32(uint32_t(4 + data.size())).bytes(data);
    if (!(options & 4) && full.size() > size) store_le32(full.buf.data(), uint32_t(size));   // FSOPT_REPORT_FULLSIZE off
    s.mem.write(buf, full.buf.data(), std::min<uint64_t>(full.size(), size));
    return 0;
}

int64_t sys_getattrlist(Sys& s) {
    uint32_t options = s.uarg(4);
    std::string g = s.resolve(s.path(s.a[0]), !(options & 1));     // FSOPT_NOFOLLOW
    s.existing(g);
    return write_attrs(s, g, s.a[1], s.a[2], s.a[3], options);
}

int64_t sys_fgetattrlist(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    std::string g = f->current_path();
    s.existing(g);
    return write_attrs(s, g, s.a[1], s.a[2], s.a[3], s.uarg(4));
}

// getdirentriesattr(fd, alist, buf, size, count*, basep*, newstate*, options)
int64_t sys_getdirentriesattr(Sys& s) {
    FileRef f = s.p.fd(s.iarg(0));
    auto al = s.mem.load<attrlist>(s.a[1]);
    uint64_t buf = s.a[2], size = s.a[3], countp = s.a[4], basep = s.a[5];
    uint64_t newstatep = s.arg(6);
    std::vector<std::string> names;
    s.k.vfs().list(f->path, &names);
    std::sort(names.begin(), names.end());
    uint32_t maxcount = s.mem.r32(countp);
    Writer out;
    uint32_t n = 0;
    uint64_t i = f->pos;
    while (i < names.size() && n < maxcount) {
        std::string g = join(f->path, names[i]);
        if (!s.k.vfs().exists(g)) {
            i++;
            continue;
        }
        auto rec = pack_attrs(s, g, al, &names[i]);
        if (out.size() + rec.size() + 4 > size) break;
        out.u32(uint32_t(rec.size() + 4)).bytes(rec);
        n++;
        i++;
    }
    f->pos = i;
    s.mem.write(buf, out.buf.data(), out.size());
    s.mem.w32(countp, n);
    if (basep) s.mem.w32(basep, uint32_t(i));
    if (newstatep) s.mem.w32(newstatep, 0);
    return i >= names.size() ? 1 : 0;
}

// fsgetpath(buf, size, fsid*, objid)
int64_t sys_fsgetpath(Sys& s) {
    std::string g;
    int32_t dev = s.a[2] ? int32_t(s.mem.r32(s.a[2])) : kVolumeDev;
    if (int r = s.k.vfs().vol_path(dev, s.a[3] & 0xFFFFFFFF, &g); r < 0) throw Errno{-r};
    if (g.size() + 1 > s.a[1]) throw Errno{kERANGE};
    s.mem.write(s.a[0], g.c_str(), g.size() + 1);
    return int64_t(g.size() + 1);
}

}  // namespace

void add_attr_calls(Registry& r) {
    r["getattrlist"] = sys_getattrlist;
    r["fgetattrlist"] = sys_fgetattrlist;
    r["getdirentriesattr"] = sys_getdirentriesattr;
    r["fsgetpath"] = sys_fsgetpath;
}

}  // namespace champagne::kernel::bsd
