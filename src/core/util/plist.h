// A small property list reader: XML and binary ("bplist00") formats.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace champagne::plist {

struct Value;
using Array = std::vector<Value>;
using Dict = std::map<std::string, Value>;

struct Value {
    std::variant<std::monostate, bool, int64_t, double, std::string, std::vector<uint8_t>,
                 std::shared_ptr<Array>, std::shared_ptr<Dict>>
        v;

    bool is_dict() const { return std::holds_alternative<std::shared_ptr<Dict>>(v); }
    bool is_array() const { return std::holds_alternative<std::shared_ptr<Array>>(v); }
    bool is_string() const { return std::holds_alternative<std::string>(v); }
    const Dict* dict() const;
    const Array* array() const;
    const std::string* string() const;
    std::optional<bool> boolean() const;
    std::optional<int64_t> integer() const;
    // dict lookup; nullptr if absent or not a dict
    const Value* get(const std::string& key) const;
};

// Parses either format; nullopt if the data is not a property list.
std::optional<Value> parse(std::span<const uint8_t> data);

}  // namespace champagne::plist
