// The VFS metadata store: what the host file system can't be trusted to
// keep the same on every host. It lives in the overlay
// (<overlay>/.champagne-meta, an append-only log) and holds:
//
//  * file ids: stable HFS+-style ids per guest path, so stat, getattrlist,
//    getdirentries and volfs (/.vol/<fsid>/<id>, how CarbonCore turns
//    FSRefs back into paths) agree on every host;
//  * ownership and mode changes (chown, chmod), and who created a file;
//  * extended attributes (FinderInfo, resource forks and the rest).
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "kernel/bsd/vfs/fold.h"

namespace champagne::kernel::bsd {

class MetaStore {
public:
    // Loads the log at `file` (creating it on first write).
    explicit MetaStore(std::string file);
    ~MetaStore();
    MetaStore(const MetaStore&) = delete;

    // ---- file ids ------------------------------------------------------------
    static constexpr uint64_t kRootId = 2;
    uint64_t id_for(const std::string& g);              // assigns on first use
    std::optional<std::string> path_for(uint64_t id) const;

    // ---- namespace changes ---------------------------------------------------
    void renamed(const std::string& from, const std::string& to);   // children move too
    void removed(const std::string& g);

    // ---- ownership -------------------------------------------------------------
    struct Owner {
        std::optional<uint32_t> uid, gid, mode;         // mode: permission bits only
    };
    Owner owner(const std::string& g) const;
    void set_owner(const std::string& g, std::optional<uint32_t> uid, std::optional<uint32_t> gid);
    void set_mode(const std::string& g, uint32_t mode);

    // ---- extended attributes -----------------------------------------------------
    std::optional<std::vector<uint8_t>> xattr(const std::string& g, const std::string& name) const;
    std::vector<std::string> xattr_names(const std::string& g) const;
    void set_xattr(const std::string& g, const std::string& name, std::vector<uint8_t> value);
    bool remove_xattr(const std::string& g, const std::string& name);

    // ---- whiteouts: entries of the read-only root the guest deleted ----------------
    // Compared ignoring case, as names are.
    bool whited_out(const std::string& g) const { return !whiteouts_.empty() && whiteouts_.count(fold_name(g)) > 0; }
    void white_out(const std::string& g);
    void restore(const std::string& g);     // created again

private:
    void load();
    void append(const std::string& line);
    void compact();

    std::string file_;
    int fd_ = -1;
    size_t records_ = 0;
    uint64_t next_id_ = 16;
    std::unordered_map<std::string, uint64_t> ids_;
    std::unordered_map<uint64_t, std::string> paths_;
    std::map<std::string, Owner> owners_;
    std::map<std::string, std::map<std::string, std::vector<uint8_t>>> xattrs_;
    std::map<std::string, std::string> whiteouts_;     // folded path -> path
};

}  // namespace champagne::kernel::bsd
