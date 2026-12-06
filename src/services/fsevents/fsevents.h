// com.apple.FSEvents, answered natively in place of 10.6's fseventsd
// (docs/fsevents.md): clients of the FSEvents API (CarbonCore's
// FSEventStream: the Open and Save panels, the Finder, fontd) register
// paths, and hear which directories under them changed, from the VFS's
// change notifications.
#pragma once

#include <memory>
#include <set>
#include <string>
#include <vector>

#include "kernel/bsd/vfs/vfs.h"
#include "services/service.h"

namespace champagne::services {

class FsEvents final : public Service {
public:
    explicit FsEvents(kernel::Kernel& k);
    ~FsEvents() override;

    static constexpr uint32_t kMustScanSubDirs = 0x1, kHistoryDone = 0x10;     // event flags (10.6)

protected:
    std::optional<KMsg> handle(KMsg& m) override;

private:
    struct Stream {
        PortRef client;                 // the client's port for callback_rpc
        PortRef handle;                 // ours, the destination of its flush and unregister
        uint32_t pid = 0;
        int32_t dev = 0;                // 0: absolute paths; else relative to that file system
        std::string root;               // dev's mount point ("" for dev 0)
        std::vector<std::string> paths; // canonical guest paths watched
        uint64_t latency_ns = 0;
        uint32_t flags = 0;             // FSEventStreamCreateFlags
        std::set<std::string> pending;  // changed directories not yet sent
        uint64_t callout = 0;
        uint64_t last_sent = 0;
    };

    std::optional<KMsg> do_register(KMsg& m);
    void changed(const kernel::bsd::FsChange& c);
    void dirty(Stream& st, const std::string& dir);
    void flush(Stream& st);
    void send(Stream& st, const std::vector<std::string>& paths, const std::vector<uint32_t>& flags);
    Stream* stream_for(const KMsg& m);

    std::vector<std::unique_ptr<Stream>> streams_;
    uint64_t next_id_;
    std::string uuid_;
    int watch_ = 0;
};

}  // namespace champagne::services
