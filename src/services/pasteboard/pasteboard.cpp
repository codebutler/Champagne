#include "services/pasteboard/pasteboard.h"

#include <algorithm>
#include <format>
#include <string_view>
#include <utility>

#include "core/abi/errno.h"
#include "core/log.h"
#include "core/util/bytes.h"
#include "host/host.h"
#include "kernel/task.h"
#include "kernel/vm/address_space.h"

namespace champagne::services {

namespace {

constexpr uint64_t kMs = 1'000'000;
// An application puts several types there, one after another.
constexpr uint64_t kSettled = 250 * kMs;
// When the applications have the pasteboard, and between two spares: loading
// one competes with the application that is starting.
constexpr uint64_t kFirstSpare = 5000 * kMs, kBetweenSpares = 2000 * kMs;
constexpr uint64_t kGiveUp = 10'000 * kMs;
constexpr size_t kMostText = 16 << 20;

constexpr const char* kService = "com.apple.pasteboard.1";

// CFPasteboard's shared memory (CoreFoundation 550.42), named by the session.
// Every place in it is counted from its start.
constexpr std::string_view kMemory = "CFPBS:";
constexpr std::string_view kGeneral = "Apple CFPasteboard general";
constexpr uint64_t kGlobals = 0x1FF80, kGlobalsSize = 0x20;     // starts with "cfpb"
constexpr uint64_t kBoards = 0x0C, kBoardCount = 0x10;          // the places of the pasteboards
constexpr uint64_t kBoardSize = 0x38;
constexpr uint64_t kName = 0x00, kNameSize = 0x04, kChange = 0x14, kOwner = 0x18;

// Lines end as the host's do; an old program ends them as Mac OS did.
std::string host_lines(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] != '\r') out += text[i];
        else if (i + 1 == text.size() || text[i + 1] != '\n') out += '\n';
    }
    return out;
}

}  // namespace

Pasteboard::Pasteboard(kernel::Kernel& k, Bootstrap& bootstrap, std::function<void()> copying, Copied copied)
    : k_(k), bootstrap_(bootstrap), copying_(std::move(copying)), copied_(std::move(copied)) {
    k.add_poller([this] { return poll(); });
}

Pasteboard::~Pasteboard() {
    for (auto* t : {&pbcopy_, &pbpaste_, &giving_, &taking_})
        if (*t) drop(**t);
}

void Pasteboard::drop(Tool& t) {
    if (t.fd >= 0) host::fs::close(t.fd);
    t.fd = -1;
}

// What it was to do is not to happen later either.
void Pasteboard::give_up(Tool& t) {
    drop(t);
    if (kernel::Task* task = k_.find_task(t.pid)) k_.task_exit(*task, 128 + 9);
}

bool Pasteboard::poll() {
    const uint64_t now = host::monotonic_ns();
    look(now);
    give(now);
    take(now);
    keep_spares(now);
    return busy() || taking_ || changed_at_;
}

// ---- the shared memory ------------------------------------------------------

std::optional<Pasteboard::Board> Pasteboard::general() const {
    auto& table = k_.shm();
    auto it = std::find_if(table.begin(), table.end(), [](const auto& s) { return s.first.starts_with(kMemory); });
    if (it == table.end() || !it->second->obj) return std::nullopt;
    const uint8_t* p = it->second->obj->data();
    const uint64_t size = it->second->obj->size();
    auto fits = [&](uint64_t at, uint64_t n) { return at <= size && n <= size - at; };
    if (!fits(kGlobals, kGlobalsSize) || std::string_view(reinterpret_cast<const char*>(p + kGlobals), 4) != "cfpb")
        return std::nullopt;
    const uint64_t places = load_le32(p + kGlobals + kBoards), count = load_le32(p + kGlobals + kBoardCount);
    if (!fits(places, count * 4)) return std::nullopt;
    for (uint64_t i = 0; i < count; i++) {
        const uint64_t at = load_le32(p + places + i * 4);
        if (!fits(at, kBoardSize)) continue;
        const uint64_t name = load_le32(p + at + kName), length = load_le32(p + at + kNameSize);
        if (!fits(name, length) || std::string_view(reinterpret_cast<const char*>(p + name), length) != kGeneral) continue;
        return Board{load_le32(p + at + kChange), int(load_le32(p + at + kOwner))};
    }
    return std::nullopt;
}

// It is a text of the host's, one that was given up included.
bool Pasteboard::is_hosts(const Board& board) const {
    return board.owner == giver_ || late_.contains(board.owner);
}

void Pasteboard::look(uint64_t now) {
    const auto board = general();
    if (!board) return;
    if (!next_spare_) next_spare_ = now + kFirstSpare;
    if (board->change == seen_) return;
    seen_ = board->change;
    // The server may still have a text of the host's that was given up.
    const bool is_late = late_.contains(board->owner);
    const bool is_guests = !is_hosts(*board);
    if (is_late) lacks_ = true;         // whatever it went over was newer
    // What the host waits for comes even if its own text is there by now.
    if (is_guests || changed_at_) changed_at_ = now;
    if (is_guests) {
        copied_at_ = now;
        lacks_ = false;
        // What is still on its way there is older.
        if (giving_) {
            late_.insert(giving_->pid);
            give_up(*giving_);
            giving_.reset();
        }
        copying_();
    }
    CHP_LOG(Pasteboard, "[pasteboard] change {} by pid {}", board->change, board->owner);
}

// ---- 10.6's tools -----------------------------------------------------------

std::optional<Pasteboard::Tool> Pasteboard::start(bool copies) {
    if (broken_) return std::nullopt;
    const std::string program = copies ? "/usr/bin/pbcopy" : "/usr/bin/pbpaste";
    int ends[2];
    if (host::fs::pipe(ends) < 0) return std::nullopt;
    const auto [mine, its] = copies ? std::pair{ends[1], ends[0]} : std::pair{ends[0], ends[1]};
    host::fs::set_nonblocking(mine, true);
    const kernel::Config& c = k_.config();
    const std::vector<std::string> env = {
        "HOME=" + c.home,       "USER=" + c.user, "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "TMPDIR=/tmp/",
        "LANG=en_US.UTF-8",     // the encoding of what they read and write
        std::format("__CF_USER_TEXT_ENCODING={:#x}:0:0", c.uid),
    };
    kernel::SpawnOptions o;
    o.uid = c.uid;
    (copies ? o.stdin_fd : o.stdout_fd) = its;
    try {
        const int pid = k_.spawn(program, {program}, env, o)->pid();
        if (!copies) bootstrap_.hold(pid, kService);
        return Tool{pid, mine};
    } catch (const std::exception& e) {
        CHP_WARN("[pasteboard] {}: {}: the clipboard is not shared", program, e.what());
        host::fs::close(mine);
        broken_ = true;
        return std::nullopt;
    }
}

// The one that waits, if it is still there, or a new one.
std::optional<Pasteboard::Tool> Pasteboard::spare(std::optional<Tool>& kept, bool copies) {
    std::optional<Tool> t = std::exchange(kept, std::nullopt);
    if (t && k_.find_task(t->pid)) return t;
    if (t) drop(*t);
    return start(copies);
}

void Pasteboard::keep_spares(uint64_t now) {
    if (!next_spare_ || now < next_spare_ || giving_ || taking_) return;
    for (auto [kept, copies] : {std::pair{&pbpaste_, false}, std::pair{&pbcopy_, true}}) {
        if (*kept) continue;
        *kept = start(copies);
        next_spare_ = now + kBetweenSpares;
        return;
    }
}

// ---- to the guest -----------------------------------------------------------

void Pasteboard::paste(std::string text, uint64_t asked) {
    lacks_ = true;
    if (broken_) return;
    if (text.size() > kMostText) text.clear();
    next_ = std::move(text);
    asked_at_ = asked;
}

void Pasteboard::give(uint64_t now) {
    if (giving_) {
        while (giving_->fd >= 0) {
            const int64_t n = host::fs::write(giving_->fd, text_.data() + sent_, text_.size() - sent_);
            if (n == -abi::kEAGAIN) break;
            if (n > 0) sent_ += size_t(n);
            if (n <= 0 || sent_ == text_.size()) drop(*giving_);        // the end of its input
        }
        // It ends once the text is there.
        const bool stuck = now - given_at_ > kGiveUp;
        if (k_.find_task(giving_->pid) && !stuck) return;
        CHP_LOG(Pasteboard, "[pasteboard] {} bytes from the host{}", sent_, stuck ? ": given up" : "");
        if (stuck) {
            late_.insert(giving_->pid);
            give_up(*giving_);
        } else {
            drop(*giving_);
        }
        giving_.reset();
        if (const auto board = general(); !stuck && board && board->owner == giver_) {
            shared_ = std::move(text_);
            shared_at_ = board->change;
            lacks_ = false;
        }
    }
    if (!next_) return;
    // What the guest itself copied comes back when it is pasted there: left
    // alone, it keeps its styles. What it copied since the host was asked, or
    // what the host does not have yet, is newer.
    const auto board = general();
    const bool nothing = next_->empty() && !board;
    const bool there = nothing || changed_at_ || taking_ || asked_at_ <= copied_at_ || (board && board->change == shared_at_ && *next_ == shared_);
    if (there) lacks_ = board && late_.contains(board->owner);
    else if ((giving_ = spare(pbcopy_, true))) {
        text_ = std::move(*next_);
        sent_ = 0;
        given_at_ = now;
        giver_ = giving_->pid;
    }
    next_.reset();
}

// ---- from the guest ---------------------------------------------------------

void Pasteboard::take(uint64_t now) {
    if (!taking_) {
        if (!changed_at_ || now - changed_at_ < kSettled) return;
        changed_at_ = 0;
        if (!(taking_ = spare(pbpaste_, false))) return copied_(std::nullopt);
        taken_.clear();
        taken_at_ = now;
        bootstrap_.let_go(taking_->pid);
    }
    char part[16384];
    int64_t n;
    while ((n = host::fs::read(taking_->fd, part, sizeof part)) > 0 && taken_.size() <= kMostText)
        taken_.append(part, size_t(n));
    if (n == -abi::kEAGAIN && now - taken_at_ < kGiveUp) return;
    if (n == 0) drop(*taking_);
    else give_up(*taking_);
    taking_.reset();
    CHP_LOG(Pasteboard, "[pasteboard] {} bytes from the guest", taken_.size());
    if (changed_at_) return;        // there is more already
    // Nothing, or nobody could say: what was copied is no text. The host hears
    // of it all the same, or it would go on with what was copied before.
    // So it is if a text of the host's went over it before it was read: that one
    // is older.
    const auto board = general();
    const bool is_gone = board && is_hosts(*board);
    if (is_gone) lacks_ = true;
    const bool is_text = n == 0 && !taken_.empty() && !is_gone;
    shared_ = is_text ? std::optional(host_lines(taken_)) : std::nullopt;
    shared_at_ = seen_;
    copied_(shared_);
}

}  // namespace champagne::services
