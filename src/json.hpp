#pragma once
// Minimal JSON reading (P1689 output of compilers and scanners) and writing
// (diagnostic output). Inputs are bounded tool outputs; the parser rejects
// anything malformed instead of guessing.
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace cxx::json {

struct Value;
using Array = std::vector<Value>;
using Object = std::map<std::string, Value, std::less<>>;

struct Value {
    std::variant<std::nullptr_t, bool, double, std::string,
                 std::shared_ptr<Array>, std::shared_ptr<Object>>
        data = nullptr;

    bool is_object() const;
    bool is_array() const;
    bool is_string() const;
    const Object &object() const;
    const Array &array() const;
    const std::string &string() const;
    // Member lookup on an object; nullptr when absent or not an object.
    const Value *find(std::string_view key) const;
};

// Throws cxx::Error on malformed input or nesting deeper than 64.
Value parse(std::string_view text);

// A JSON string literal, quotes included.
std::string quote(std::string_view text);

} // namespace cxx::json
