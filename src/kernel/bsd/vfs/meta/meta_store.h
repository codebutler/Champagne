// The VFS metadata store: what the host file system can't be trusted to
// keep the same on every host. It lives in the overlay
// (<overlay>/.champagne-meta, an append-only log) and holds:
//
//  * file ids: stable HFS+-style ids per guest path, so stat, getattrlist,
//    getdirentries and volfs (/.vol/<fsid>/<id>, how CarbonCore turns
//    FSRefs back into paths) agree on every host;
//  * ownership and mode changes (chown, chmod), and who created a file;
//  * extended attributes (FinderInfo, resource forks and the rest).
//
// A change the guest asked for that can't be written down (a full disk) is
// refused: the call returns -errno and nothing has changed. What it can't
// be told of (an id given to a file, what goes with a removed one) is kept
// and written before the next record.
#pragma once

#include <cstdint>
#include <functional>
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
    // Writes the rename down, then has `move` make it; when that fails the
    // record is taken back. Children move too. `hide`: the root has a
    // `from`, which is whited out by the same record.
    int rename(const std::string& from, const std::string& to, bool hide, const std::function<int()>& move);
    void removed(const std::string& g);

    // ---- ownership -------------------------------------------------------------
    struct Owner {
        std::optional<uint32_t> uid, gid, mode;         // mode: permission bits only
    };
    Owner owner(const std::string& g) const;
    int set_owner(const std::string& g, std::optional<uint32_t> uid, std::optional<uint32_t> gid);
    int set_mode(const std::string& g, uint32_t mode);

    // ---- extended attributes -----------------------------------------------------
    std::optional<std::vector<uint8_t>> xattr(const std::string& g, const std::string& name) const;
    std::vector<std::string> xattr_names(const std::string& g) const;
    int set_xattr(const std::string& g, const std::string& name, std::vector<uint8_t> value);
    int remove_xattr(const std::string& g, const std::string& name);    // -ENOATTR if there is none

    // ---- whiteouts: entries of the read-only root the guest deleted ----------------
    // Compared ignoring case, as names are.
    bool whited_out(const std::string& g) const { return !whiteouts_.empty() && whiteouts_.count(fold_name(g)) > 0; }
    int white_out(const std::string& g);
    int restore(const std::string& g);      // created again
    // For what has happened already: in effect at once, written when it can be.
    void must_white_out(const std::string& g);
    void must_restore(const std::string& g);

private:
    void load();
    int append(const std::string& line);    // 0 once it is in the file, else -errno and it is not
    void owe(const std::string& line);      // written now, or before the next record
    int put(const std::string& text);
    void cut(int64_t at, int64_t end);
    int open_log();
    void compact();
    bool drop(const std::string& g);        // from memory; whether there was anything

    std::string file_;
    int fd_ = -1;
    int64_t torn_ = -1;                     // where a last line without its end starts,
    int64_t torn_end_ = 0;                  // and where the file ended then
    int64_t end_ = 0;                       // where it ended after our last record
    std::string owed_;
    int told_ = 0;                          // the error last logged
    size_t records_ = 0;
    uint64_t next_id_ = 16;
    std::unordered_map<std::string, uint64_t> ids_;
    std::unordered_map<uint64_t, std::string> paths_;
    std::map<std::string, Owner> owners_;
    std::map<std::string, std::map<std::string, std::vector<uint8_t>>> xattrs_;
    std::map<std::string, std::string> whiteouts_;     // folded path -> path
};

}  // namespace champagne::kernel::bsd
