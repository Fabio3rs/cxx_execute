#include "json.hpp"
#include "../include/cxx_execute.hpp"
#include <charconv>

namespace cxx::json {
namespace {
constexpr unsigned kMaxDepth = 64;

class Parser {
  public:
    explicit Parser(std::string_view text) : text_(text) {}

    Value document() {
        auto value = parse_value(0);
        skip_space();
        if (position_ != text_.size()) {
            fail("trailing data");
        }
        return value;
    }

  private:
    std::string_view text_;
    std::size_t position_ = 0;

    [[noreturn]] void fail(const std::string &what) const {
        throw Error("invalid JSON at offset " + std::to_string(position_) +
                    ": " + what);
    }

    void skip_space() {
        while (position_ < text_.size() &&
               (text_[position_] == ' ' || text_[position_] == '\n' ||
                text_[position_] == '\r' || text_[position_] == '\t')) {
            ++position_;
        }
    }

    bool consume(char c) {
        skip_space();
        if (position_ < text_.size() && text_[position_] == c) {
            ++position_;
            return true;
        }
        return false;
    }

    void expect(char c) {
        if (!consume(c)) {
            fail(std::string("expected '") + c + "'");
        }
    }

    bool literal(std::string_view word) {
        if (text_.substr(position_, word.size()) == word) {
            position_ += word.size();
            return true;
        }
        return false;
    }

    static void append_utf8(std::string &out, std::uint32_t code) {
        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else if (code < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (code >> 18)));
            out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
    }

    std::uint32_t hex4() {
        if (position_ + 4 > text_.size()) {
            fail("truncated escape");
        }
        std::uint32_t value = 0;
        auto [end, error] = std::from_chars(
            text_.data() + position_, text_.data() + position_ + 4, value, 16);
        if (error != std::errc{} || end != text_.data() + position_ + 4) {
            fail("invalid escape");
        }
        position_ += 4;
        return value;
    }

    std::string parse_string() {
        expect('"');
        std::string out;
        while (true) {
            if (position_ >= text_.size()) {
                fail("unterminated string");
            }
            char c = text_[position_++];
            if (c == '"') {
                return out;
            }
            if (static_cast<unsigned char>(c) < 0x20) {
                fail("control character in string");
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (position_ >= text_.size()) {
                fail("truncated escape");
            }
            char e = text_[position_++];
            switch (e) {
            case '"':
            case '\\':
            case '/':
                out.push_back(e);
                break;
            case 'b':
                out.push_back('\b');
                break;
            case 'f':
                out.push_back('\f');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            case 'u': {
                auto code = hex4();
                if (code >= 0xD800 && code < 0xDC00) {
                    if (!literal("\\u")) {
                        fail("unpaired surrogate");
                    }
                    auto low = hex4();
                    if (low < 0xDC00 || low >= 0xE000) {
                        fail("unpaired surrogate");
                    }
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                } else if (code >= 0xDC00 && code < 0xE000) {
                    fail("unpaired surrogate");
                }
                append_utf8(out, code);
                break;
            }
            default:
                fail("invalid escape");
            }
        }
    }

    Value parse_value(unsigned depth) {
        if (depth > kMaxDepth) {
            fail("nesting too deep");
        }
        skip_space();
        if (position_ >= text_.size()) {
            fail("unexpected end");
        }
        char c = text_[position_];
        if (c == '{') {
            ++position_;
            auto object = std::make_shared<Object>();
            if (!consume('}')) {
                do {
                    skip_space();
                    auto key = parse_string();
                    expect(':');
                    auto value = parse_value(depth + 1);
                    if (!object->emplace(std::move(key), std::move(value))
                             .second) {
                        fail("duplicate key");
                    }
                } while (consume(','));
                expect('}');
            }
            return Value{object};
        }
        if (c == '[') {
            ++position_;
            auto array = std::make_shared<Array>();
            if (!consume(']')) {
                do {
                    array->push_back(parse_value(depth + 1));
                } while (consume(','));
                expect(']');
            }
            return Value{array};
        }
        if (c == '"') {
            return Value{parse_string()};
        }
        if (literal("true")) {
            return Value{true};
        }
        if (literal("false")) {
            return Value{false};
        }
        if (literal("null")) {
            return Value{nullptr};
        }
        double number = 0;
        auto [end, error] = std::from_chars(
            text_.data() + position_, text_.data() + text_.size(), number);
        if (error != std::errc{} || end == text_.data() + position_) {
            fail("unexpected character");
        }
        position_ = static_cast<std::size_t>(end - text_.data());
        return Value{number};
    }
};
} // namespace

bool Value::is_object() const {
    return std::holds_alternative<std::shared_ptr<Object>>(data);
}

bool Value::is_array() const {
    return std::holds_alternative<std::shared_ptr<Array>>(data);
}

bool Value::is_string() const {
    return std::holds_alternative<std::string>(data);
}

const Object &Value::object() const {
    if (!is_object()) {
        throw Error("JSON value is not an object");
    }
    return *std::get<std::shared_ptr<Object>>(data);
}

const Array &Value::array() const {
    if (!is_array()) {
        throw Error("JSON value is not an array");
    }
    return *std::get<std::shared_ptr<Array>>(data);
}

const std::string &Value::string() const {
    if (!is_string()) {
        throw Error("JSON value is not a string");
    }
    return std::get<std::string>(data);
}

const Value *Value::find(std::string_view key) const {
    if (!is_object()) {
        return nullptr;
    }
    const auto &members = object();
    auto it = members.find(key);
    return it == members.end() ? nullptr : &it->second;
}

Value parse(std::string_view text) { return Parser(text).document(); }

std::string quote(std::string_view text) {
    std::string out = "\"";
    for (char c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                constexpr std::string_view digits = "0123456789abcdef";
                out += "\\u00";
                out.push_back(digits[(static_cast<unsigned char>(c) >> 4)]);
                out.push_back(digits[static_cast<unsigned char>(c) & 0xF]);
            } else {
                out.push_back(c);
            }
        }
    }
    out.push_back('"');
    return out;
}

} // namespace cxx::json
