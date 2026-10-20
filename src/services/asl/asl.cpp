#include "services/asl/asl.h"

#include <cstdio>
#include <regex>

#include "core/log.h"

namespace champagne::services {

std::optional<KMsg> Logger::handle(KMsg& m) {
    static const std::regex message(R"(\[Message ([\s\S]*?)\](?: \[|$))");
    static const std::regex sender(R"(\[Sender ([^\]]*)\])");
    std::vector<std::string> blobs;
    for (auto& d : m.descs)
        if (d.kind == kernel::mach::Descriptor::Kind::Ool) blobs.emplace_back(d.data.begin(), d.data.end());
    blobs.emplace_back(m.body.begin(), m.body.end());
    for (auto& text : blobs) {
        while (!text.empty() && text.back() == '\0') text.pop_back();
        std::smatch mm, ms;
        if (std::regex_search(text, mm, message)) {
            std::string who = std::regex_search(text, ms, sender) ? ms[1].str() : "?";
            std::string msg = mm[1].str();
            while (!msg.empty() && (msg.back() == '\0' || msg.back() == '\n')) msg.pop_back();
            std::fprintf(stderr, "[asl %s] %s\n", who.c_str(), msg.c_str());
            return std::nullopt;
        }
    }
    CHP_LOG(Asl, "message {}", m.id);
    return std::nullopt;
}

}  // namespace champagne::services
