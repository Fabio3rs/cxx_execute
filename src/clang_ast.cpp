#include "clang_ast.hpp"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>

namespace cxx::ast {
namespace {

// A pull tokenizer over the dump with the dumper's location state.
class Reader {
  public:
    explicit Reader(const ByteSource &source) : source_(source) {}

    std::uint64_t bytes() const { return consumed_ + pos_; }
    std::size_t max_depth() const { return max_depth_; }
    const std::string &file() const { return file_; }
    long line() const { return line_; }

    bool at_end() {
        whitespace();
        return !fill();
    }

    char peek() {
        if (!fill()) {
            fail("unexpected end of the AST dump");
        }
        return chunk_[pos_];
    }

    void expect(char c) {
        whitespace();
        if (peek() != c) {
            fail(std::string("expected '") + c + "'");
        }
        ++pos_;
    }

    // Consumes a ',' or the closing character; true when closed.
    bool next_member(char close) {
        whitespace();
        char c = peek();
        if (c == ',') {
            ++pos_;
            return false;
        }
        if (c == close) {
            ++pos_;
            return true;
        }
        fail(std::string("expected ',' or '") + close + "'");
    }

    // Begins an object or array: true when it is empty (and consumed).
    bool open(char open, char close) {
        expect(open);
        whitespace();
        if (peek() == close) {
            ++pos_;
            return true;
        }
        return false;
    }

    std::string string() {
        expect('"');
        std::string out;
        for (;;) {
            if (!fill()) {
                fail("unterminated string");
            }
            auto rest = chunk_.substr(pos_);
            auto stop = rest.find_first_of("\"\\");
            if (stop == std::string_view::npos) {
                out.append(rest);
                pos_ = chunk_.size();
                continue;
            }
            out.append(rest.substr(0, stop));
            pos_ += stop;
            if (chunk_[pos_++] == '"') {
                return out;
            }
            escape(out);
        }
    }

    void skip_string() {
        expect('"');
        for (;;) {
            if (!fill()) {
                fail("unterminated string");
            }
            auto rest = chunk_.substr(pos_);
            auto stop = rest.find_first_of("\"\\");
            if (stop == std::string_view::npos) {
                pos_ = chunk_.size();
                continue;
            }
            pos_ += stop;
            if (chunk_[pos_++] == '"') {
                return;
            }
            get();
        }
    }

    // A number, true, false or null, as written.
    std::string scalar() {
        whitespace();
        std::string out;
        while (fill()) {
            char c = chunk_[pos_];
            if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\n' ||
                c == '\r' || c == '\t') {
                break;
            }
            out += c;
            ++pos_;
        }
        if (out.empty()) {
            fail("expected a value");
        }
        return out;
    }

    bool boolean() { return scalar() == "true"; }

    long integer() {
        auto text = scalar();
        long value = 0;
        auto [end, ec] =
            std::from_chars(text.data(), text.data() + text.size(), value);
        if (ec != std::errc() || end != text.data() + text.size()) {
            fail("expected an integer");
        }
        return value;
    }

    // Skips one value of any shape without recursion, observing the
    // "file" and "line" members of location objects (every object but the
    // value of "includedFrom").
    void skip(bool included_from = false) {
        struct Frame {
            bool object;
            bool included_from;
        };
        std::vector<Frame> stack;
        auto begin_value = [&](bool inside_included_from) {
            whitespace();
            char c = peek();
            if (c == '{' || c == '[') {
                ++pos_;
                stack.push_back({c == '{', inside_included_from});
                max_depth_ = std::max(max_depth_, depth_ + stack.size());
                whitespace();
                if (peek() == (c == '{' ? '}' : ']')) {
                    ++pos_;
                    stack.pop_back();
                }
            } else if (c == '"') {
                skip_string();
            } else {
                scalar();
            }
        };
        begin_value(included_from);
        bool first = true;
        while (!stack.empty()) {
            auto frame = stack.back();
            if (!first && next_member(frame.object ? '}' : ']')) {
                stack.pop_back();
                continue;
            }
            first = false;
            if (!frame.object) {
                auto size = stack.size();
                begin_value(false);
                first = stack.size() > size;
                continue;
            }
            auto key = string();
            expect(':');
            if (!frame.included_from && key == "file") {
                file_ = string();
            } else if (!frame.included_from && key == "line") {
                line_ = integer();
            } else {
                auto size = stack.size();
                begin_value(key == "includedFrom");
                first = stack.size() > size;
            }
        }
    }

    // A location object: its file and line (the expansion location's for
    // a macro expansion), after updating the state.
    std::pair<std::string, long> location() {
        if (open('{', '}')) {
            return {};
        }
        bool expansion = false;
        std::pair<std::string, long> result;
        do {
            auto key = string();
            expect(':');
            if (key == "file") {
                file_ = string();
            } else if (key == "line") {
                line_ = integer();
            } else if (key == "includedFrom") {
                skip(true);
            } else if (key == "expansionLoc") {
                skip();
                result = {file_, line_};
                expansion = true;
            } else {
                skip();
            }
        } while (!next_member('}'));
        return expansion ? result : std::pair{file_, line_};
    }

    struct Depth {
        Reader &reader;
        explicit Depth(Reader &r) : reader(r) {
            ++reader.depth_;
            reader.max_depth_ = std::max(reader.max_depth_, reader.depth_);
        }
        ~Depth() { --reader.depth_; }
        Depth(const Depth &) = delete;
        Depth &operator=(const Depth &) = delete;
    };

    [[noreturn]] void fail(const std::string &what) const {
        throw Error("malformed AST dump at byte " +
                    std::to_string(consumed_ + pos_) + ": " + what);
    }

  private:
    const ByteSource &source_;
    std::string_view chunk_;
    std::size_t pos_ = 0;
    std::uint64_t consumed_ = 0;
    std::string file_;
    long line_ = 0;
    std::size_t depth_ = 0, max_depth_ = 0;

    bool fill() {
        while (pos_ >= chunk_.size()) {
            consumed_ += chunk_.size();
            pos_ = 0;
            chunk_ = {};
            std::string_view next;
            if (!source_(next)) {
                return false;
            }
            chunk_ = next;
        }
        return true;
    }

    char get() {
        char c = peek();
        ++pos_;
        return c;
    }

    void whitespace() {
        while (fill()) {
            char c = chunk_[pos_];
            if (c != ' ' && c != '\n' && c != '\r' && c != '\t') {
                return;
            }
            ++pos_;
        }
    }

    unsigned hex4() {
        unsigned value = 0;
        for (int i = 0; i < 4; ++i) {
            char h = get();
            unsigned digit = 0;
            if (h >= '0' && h <= '9') {
                digit = static_cast<unsigned>(h - '0');
            } else if (h >= 'a' && h <= 'f') {
                digit = static_cast<unsigned>(h - 'a' + 10);
            } else if (h >= 'A' && h <= 'F') {
                digit = static_cast<unsigned>(h - 'A' + 10);
            } else {
                fail("invalid \\u escape");
            }
            value = value * 16 + digit;
        }
        return value;
    }

    void escape(std::string &out) {
        char c = get();
        switch (c) {
        case '"':
        case '\\':
        case '/':
            out += c;
            return;
        case 'b':
            out += '\b';
            return;
        case 'f':
            out += '\f';
            return;
        case 'n':
            out += '\n';
            return;
        case 'r':
            out += '\r';
            return;
        case 't':
            out += '\t';
            return;
        case 'u':
            break;
        default:
            fail("invalid escape");
        }
        unsigned code = hex4();
        if (code >= 0xD800 && code < 0xDC00) {
            if (get() != '\\' || get() != 'u') {
                fail("unpaired surrogate");
            }
            unsigned low = hex4();
            if (low < 0xDC00 || low >= 0xE000) {
                fail("unpaired surrogate");
            }
            code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
        } else if (code >= 0xDC00 && code < 0xE000) {
            fail("unpaired surrogate");
        }
        auto put = [&](unsigned v) { out += static_cast<char>(v); };
        if (code < 0x80) {
            put(code);
        } else if (code < 0x800) {
            put(0xC0 | (code >> 6));
            put(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            put(0xE0 | (code >> 12));
            put(0x80 | ((code >> 6) & 0x3F));
            put(0x80 | (code & 0x3F));
        } else {
            put(0xF0 | (code >> 18));
            put(0x80 | ((code >> 12) & 0x3F));
            put(0x80 | ((code >> 6) & 0x3F));
            put(0x80 | (code & 0x3F));
        }
    }
};

bool container_kind(std::string_view kind) {
    return kind == "TranslationUnitDecl" || kind == "NamespaceDecl" ||
           kind == "LinkageSpecDecl" || kind == "ExportDecl";
}

// Reads the declarations of a namespace-scope context.
class Collector {
  public:
    Collector(Reader &reader, Dump &dump) : reader_(reader), dump_(dump) {}

    // One declaration object; members of containers are read recursively
    // (namespace nesting is shallow), anything else is skipped.
    void declaration(bool namespace_scope) {
        Reader::Depth depth(reader_);
        Declaration d;
        d.scope = scope_;
        d.inline_scope = inline_scope_;
        d.language = language_;
        d.exported = exported_;
        bool has_kind = false;
        if (reader_.open('{', '}')) {
            return;
        }
        do {
            auto key = reader_.string();
            reader_.expect(':');
            if (key == "id") {
                d.id = reader_.string();
            } else if (key == "kind") {
                d.kind = reader_.string();
                has_kind = true;
            } else if (key == "loc") {
                std::tie(d.file, d.line) = reader_.location();
            } else if (key == "name") {
                d.name = reader_.string();
            } else if (key == "isImplicit") {
                d.implicit = reader_.boolean();
            } else if (key == "storageClass") {
                d.storage = reader_.string();
            } else if (key == "inline") {
                d.inline_specified = reader_.boolean();
            } else if (key == "isInline") {
                d.inline_namespace = reader_.boolean();
            } else if (key == "constexpr") {
                d.constexpr_specified = reader_.boolean();
            } else if (key == "completeDefinition") {
                d.complete_definition = reader_.boolean();
            } else if (key == "scopedEnumTag") {
                d.scoped_enum = true;
                reader_.skip();
            } else if (key == "parentDeclContextId") {
                d.out_of_line = true;
                reader_.skip();
            } else if (key == "language") {
                d.language = reader_.string();
            } else if (key == "type") {
                d.type = member(key, "qualType");
            } else if (key == "target") {
                reference(key, d.target, d.target_name);
            } else if (key == "nominatedNamespace") {
                reference(key, d.nominated, d.nominated_name);
            } else if (key == "inner" && has_kind && container_kind(d.kind)) {
                members(d);
            } else if (key == "inner" && d.kind == "EnumDecl") {
                enumerators(d);
            } else if (key == "inner" &&
                       (d.kind == "FunctionTemplateDecl" || d.kind == "VarTemplateDecl")) {
                template_storage(d);
            } else {
                reader_.skip();
            }
        } while (!reader_.next_member('}'));
        if (!has_kind) {
            reader_.fail("declaration without a kind");
        }
        if ((namespace_scope && !container_kind(d.kind)) ||
            d.kind == "NamespaceDecl") {
            dump_.declarations.push_back(std::move(d));
        }
    }

  private:
    Reader &reader_;
    Dump &dump_;
    Strings scope_;
    std::vector<bool> inline_scope_;
    std::string language_;
    bool exported_ = false;

    // {"id": ..., "kind": ..., "name": ...}: the id is required.
    void reference(std::string_view owner, std::string &id, std::string &name) {
        if (reader_.open('{', '}')) {
            reader_.fail("empty \"" + std::string(owner) + "\"");
        }
        do {
            auto key = reader_.string();
            reader_.expect(':');
            if (key == "id") {
                id = reader_.string();
            } else if (key == "name") {
                name = reader_.string();
            } else {
                reader_.skip();
            }
        } while (!reader_.next_member('}'));
        if (id.empty()) {
            reader_.fail("\"" + std::string(owner) + "\" without \"id\"");
        }
    }

    // One string member of an object value; the others are skipped.
    std::string member(std::string_view owner, std::string_view wanted) {
        std::string value;
        if (reader_.open('{', '}')) {
            return value;
        }
        do {
            auto key = reader_.string();
            reader_.expect(':');
            if (key == wanted) {
                value = reader_.string();
            } else {
                reader_.skip();
            }
        } while (!reader_.next_member('}'));
        if (value.empty()) {
            reader_.fail("\"" + std::string(owner) + "\" without \"" +
                         std::string(wanted) + "\"");
        }
        return value;
    }

    void members(const Declaration &d) {
        const bool ns = d.kind == "NamespaceDecl";
        const bool linkage = d.kind == "LinkageSpecDecl";
        auto saved_language = language_;
        const bool saved_exported = exported_;
        if (d.kind == "ExportDecl") {
            exported_ = true;
        }
        if (ns) {
            scope_.push_back(d.name);
            inline_scope_.push_back(d.inline_namespace);
        }
        if (linkage) {
            language_ = d.language;
        }
        if (!reader_.open('[', ']')) {
            do {
                declaration(true);
            } while (!reader_.next_member(']'));
        }
        if (ns) {
            scope_.pop_back();
            inline_scope_.pop_back();
        }
        language_ = saved_language;
        exported_ = saved_exported;
    }

    void template_storage(Declaration &d) {
        if (reader_.open('[', ']')) {
            return;
        }
        const auto pattern = d.kind == "FunctionTemplateDecl" ? "FunctionDecl" : "VarDecl";
        do {
            std::string kind, storage;
            if (!reader_.open('{', '}')) {
                do {
                    auto key = reader_.string();
                    reader_.expect(':');
                    if (key == "kind") {
                        kind = reader_.string();
                    } else if (key == "storageClass") {
                        storage = reader_.string();
                    } else {
                        reader_.skip();
                    }
                } while (!reader_.next_member('}'));
            }
            if (kind == pattern && storage == "static") {
                d.storage = std::move(storage);
            }
        } while (!reader_.next_member(']'));
    }

    void enumerators(Declaration &d) {
        if (reader_.open('[', ']')) {
            return;
        }
        do {
            std::string kind, name;
            if (!reader_.open('{', '}')) {
                do {
                    auto key = reader_.string();
                    reader_.expect(':');
                    if (key == "kind") {
                        kind = reader_.string();
                    } else if (key == "name") {
                        name = reader_.string();
                    } else {
                        reader_.skip();
                    }
                } while (!reader_.next_member('}'));
            }
            if (kind == "EnumConstantDecl") {
                d.enumerators.push_back(name);
            }
        } while (!reader_.next_member(']'));
    }
};

// Bytes handed from the thread draining the compiler to the parser, with a
// bound: the producer waits while the parser is behind.
class Channel {
  public:
    static constexpr std::size_t kLimit = 8U << 20;

    // Producer side; false once the consumer stopped reading.
    bool push(std::string_view data) {
        std::unique_lock lock(mutex_);
        space_.wait(lock, [&] { return abandoned_ || queued_ < kLimit; });
        if (abandoned_) {
            return false;
        }
        chunks_.emplace_back(data);
        queued_ += data.size();
        ready_.notify_one();
        return true;
    }

    void close() {
        std::lock_guard lock(mutex_);
        closed_ = true;
        ready_.notify_one();
    }

    // Consumer side.
    bool pull(std::string_view &chunk) {
        std::unique_lock lock(mutex_);
        if (!current_.empty()) {
            queued_ -= current_.size();
            current_.clear();
            space_.notify_one();
        }
        ready_.wait(lock, [&] { return closed_ || !chunks_.empty(); });
        if (chunks_.empty()) {
            return false;
        }
        current_ = std::move(chunks_.front());
        chunks_.pop_front();
        chunk = current_;
        return true;
    }

    void abandon() {
        std::lock_guard lock(mutex_);
        abandoned_ = true;
        chunks_.clear();
        space_.notify_all();
    }

  private:
    std::mutex mutex_;
    std::condition_variable ready_, space_;
    std::deque<std::string> chunks_;
    std::string current_;
    std::size_t queued_ = 0;
    bool closed_ = false, abandoned_ = false;
};

} // namespace

Dump read_dump(const ByteSource &source) {
    Reader reader(source);
    Dump dump;
    Collector collector(reader, dump);
    if (reader.at_end()) {
        reader.fail("empty AST dump");
    }
    // A whole unit is one TranslationUnitDecl; -ast-dump-filter writes the
    // declarations it matched, each at the top (without their enclosing
    // namespaces: their scope is unknown).
    while (!reader.at_end()) {
        collector.declaration(true);
    }
    dump.bytes = reader.bytes();
    dump.max_depth = reader.max_depth();
    return dump;
}

Dump read_dump(std::string_view text) {
    bool given = false;
    return read_dump([&](std::string_view &chunk) {
        if (given) {
            return false;
        }
        given = true;
        chunk = text;
        return !text.empty();
    });
}

DumpResult dump_translation_unit(const DumpRequest &request) {
    const auto start = std::chrono::steady_clock::now();
    ProcessSpec spec;
    spec.args = request.command;
    append(spec.args, {"-fsyntax-only", "-Xclang", "-skip-function-bodies",
                       "-Xclang", "-ast-dump=json"});
    if (!request.filter.empty()) {
        append(spec.args,
               {"-Xclang", "-ast-dump-filter=" + request.filter});
    }
    spec.args.push_back(request.source.string());
    spec.scratch = request.scratch;
    spec.merge_output = false;

    Channel channel;
    spec.stdout_sink = [&](std::string_view data) {
        if (!channel.push(data)) {
            throw Error("AST dump abandoned by its reader");
        }
    };
    DumpResult result;
    std::exception_ptr parse_error;
    std::thread parser([&] {
        try {
            result.dump = read_dump([&](std::string_view &chunk) {
                return channel.pull(chunk);
            });
            // Trailing data after a failed compile is not read.
            std::string_view rest;
            while (channel.pull(rest)) {
            }
        } catch (...) {
            parse_error = std::current_exception();
            channel.abandon();
        }
    });
    try {
        result.process = process(spec);
    } catch (...) {
        channel.close();
        channel.abandon();
        parser.join();
        if (parse_error) {
            std::rethrow_exception(parse_error);
        }
        throw;
    }
    channel.close();
    parser.join();
    result.milliseconds = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - start)
                              .count();
    if (result.process.code != 0) {
        return result; // the caller reports the compiler's diagnostics
    }
    if (parse_error) {
        std::rethrow_exception(parse_error);
    }
    return result;
}

} // namespace cxx::ast
