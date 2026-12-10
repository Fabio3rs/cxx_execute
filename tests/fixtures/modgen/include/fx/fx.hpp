// Fixture library for the module facade generator (tests): one header with
// each kind of namespace-scope declaration the generator handles.
#pragma once
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#ifdef FX_BREAK
#error "FX_BREAK: the headers do not compile"
#endif

#define FX_VERSION 3

namespace foreign {
class handle; // another library's class: not exported
}

extern "C" int fx_c_api(int);

namespace fx {
inline namespace v1 {
struct point {
    int x = 0, y = 0;
};
bool operator==(const point &, const point &);
point operator+(point a, point b);
enum color { red, green, blue };
enum class shape : unsigned char { circle, square };
class widget {
  public:
    explicit widget(std::string name);
    const std::string &name() const;
    friend bool operator<(const widget &a, const widget &b) {
        return a.name() < b.name();
    }

  private:
    std::string name_;
};
template <class T> struct box {
    T value;
};
template <class T> box(T) -> box<T>;
template <class T> using boxes = std::vector<box<T>>;
template <class T> inline constexpr std::size_t size_of = sizeof(T);
template <class T>
concept boxable = requires(T t) { box<T>{t}; };
template <boxable T> box<T> make_box(T v) { return box<T>{v}; }
int area(int w, int h);
double area(double r);
using id_t = unsigned;
typedef int legacy_t;
inline constexpr int answer = 42;
const int hidden_constant = 7;    // internal linkage
extern int counter;
static int helper() { return 1; } // internal linkage
namespace {
inline int anon() { return 2; }
} // namespace
namespace detail {
inline int impl() { return 3; }
} // namespace detail
} // namespace v1
namespace literals {
inline point operator""_pt(unsigned long long v) {
    return {static_cast<int>(v), static_cast<int>(v)};
}
} // namespace literals
namespace aliases {
using fx::v1::widget;
} // namespace aliases
namespace all {
using namespace fx::v1;
} // namespace all
} // namespace fx

template <> struct std::hash<fx::point> {
    std::size_t operator()(const fx::point &p) const noexcept {
        return static_cast<std::size_t>(p.x * 31 + p.y);
    }
};
