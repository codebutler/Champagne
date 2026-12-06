#include <string>

#include "core/util/plist.h"
#include "host/host.h"
#include "test.h"

using namespace champagne;

namespace {
std::span<const uint8_t> bytes(const std::string& s) { return {reinterpret_cast<const uint8_t*>(s.data()), s.size()}; }
}  // namespace

TEST(plist_xml) {
    std::string xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>com.apple.FontWorker</string>
	<!-- a comment -->
	<key>MachServices</key>
	<dict>
		<key>com.apple.FontWorker</key>
		<true/>
	</dict>
	<key>ProgramArguments</key>
	<array><string>/a &amp; b</string><string>-x</string></array>
	<key>N</key><integer>-42</integer>
	<key>D</key><data>aGVsbG8=</data>
</dict>
</plist>)";
    auto v = plist::parse(bytes(xml));
    CHECK(v.has_value());
    CHECK_EQ(*v->get("Label")->string(), std::string("com.apple.FontWorker"));
    CHECK(v->get("MachServices")->get("com.apple.FontWorker")->boolean().value());
    CHECK_EQ(v->get("ProgramArguments")->array()->size(), size_t(2));
    CHECK_EQ(*v->get("ProgramArguments")->array()->at(0).string(), std::string("/a & b"));
    CHECK_EQ(*v->get("N")->integer(), int64_t(-42));
    auto* d = std::get_if<std::vector<uint8_t>>(&v->get("D")->v);
    CHECK(d && std::string(d->begin(), d->end()) == "hello");
}

// fseventsd's job ends its dicts with commented-out keys: the job was
// dropped, so nothing answered com.apple.FSEvents.
TEST(plist_xml_comments_before_closing_tags) {
    std::string xml = R"(<plist version="1.0">
<dict>
	<key>Label</key>
	<string>com.apple.fseventsd</string>
	<key>EnvironmentVariables</key>
	<dict>
		<!--<key>MallocScribble</key>-->
		<!--<string>1</string>-->
	</dict>
	<key>A</key>
	<array><string>x</string><!-- last --></array>
	<!-- end -->
</dict>
</plist>)";
    auto v = plist::parse(bytes(xml));
    CHECK(v.has_value());
    CHECK_EQ(*v->get("Label")->string(), std::string("com.apple.fseventsd"));
    CHECK(v->get("EnvironmentVariables")->dict()->empty());
    CHECK_EQ(v->get("A")->array()->size(), size_t(1));
}

TEST(plist_binary_launchd) {
    REQUIRE_ROOT();
    std::vector<uint8_t> data;
    CHECK(test::read_root_file(root, "/System/Library/LaunchDaemons/com.apple.syslogd.plist", &data) == 0);
    auto v = plist::parse(data);
    CHECK(v.has_value() && v->is_dict());
    CHECK_EQ(*v->get("Label")->string(), std::string("com.apple.syslogd"));
    CHECK(v->get("MachServices") && v->get("MachServices")->get("com.apple.system.logger"));
}
