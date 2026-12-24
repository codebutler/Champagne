// Shares the guest's general pasteboard with the host's clipboard, as text
// (docs/pasteboard.md).
//
// 10.6's own pasteboard server (pboard, started on demand by launchd) serves
// the guest. What it holds is in shared memory every application maps: a
// change there says that the guest copied something, and who did. The text
// itself goes through 10.6's own tools, which know every type and its
// encodings: pbpaste reads it, pbcopy sets it. Starting one takes a second or
// two, so a spare of each waits, loaded: pbcopy for its input, pbpaste for the
// answer to its look-up of the pasteboard server.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "kernel/kernel.h"
#include "services/launchd/bootstrap.h"

namespace champagne::services {

class Pasteboard {
public:
    // `copied` gets the text (UTF-8) the guest put on the pasteboard.
    Pasteboard(kernel::Kernel& k, Bootstrap& bootstrap, std::function<void(std::string text)> copied);
    ~Pasteboard();
    Pasteboard(const Pasteboard&) = delete;

    // Puts text (UTF-8) of the host's on the guest's pasteboard: it is there
    // once `busy` says no.
    void paste(std::string text);
    bool busy() const { return giving_ || next_; }

private:
    // One of 10.6's tools, and the host's end of its input or output.
    struct Tool {
        int pid = 0;
        int fd = -1;
    };
    // The general pasteboard, as the shared memory has it.
    struct Board {
        uint32_t change = 0;
        int owner = 0;                  // the process that last put something there
    };

    bool poll();
    void give(uint64_t now);
    void look(uint64_t now);
    void take(uint64_t now);
    void keep_spares(uint64_t now);
    std::optional<Board> general() const;
    std::optional<Tool> start(bool copies);
    std::optional<Tool> spare(std::optional<Tool>& kept, bool copies);
    static void drop(Tool& t);

    kernel::Kernel& k_;
    Bootstrap& bootstrap_;
    std::function<void(std::string)> copied_;
    bool broken_ = false;               // this system has no such tools

    std::optional<Tool> pbcopy_, pbpaste_;      // the spares
    uint64_t next_spare_ = 0;

    // Text on its way to the guest.
    std::optional<Tool> giving_;
    std::string text_;
    size_t sent_ = 0;
    uint64_t given_at_ = 0;
    int giver_ = 0;                     // the pbcopy that set `text_`
    std::optional<std::string> next_;

    // Text on its way from it.
    uint32_t seen_ = 0;                 // the change count
    uint64_t changed_at_ = 0;
    std::optional<Tool> taking_;
    std::string taken_;
    uint64_t taken_at_ = 0;

    // The text both have, and the change count it is there at.
    std::string shared_;
    uint32_t shared_at_ = 0;
};

}  // namespace champagne::services
