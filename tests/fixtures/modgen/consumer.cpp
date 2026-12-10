// Uses every exported kind of name through `import fx;` only.
#include <cstdio>
#include <string>
#include <unordered_set>
import fx;

int main() {
    fx::point a{1, 2}, b{3, 4};
    if (!(a + b == fx::point{4, 6})) return 1;   // namespace-scope operators
    fx::color k = fx::green;                      // unscoped enumerator
    if (k != fx::color::green) return 2;
    if (static_cast<int>(fx::shape::square) != 1) return 3;
    fx::widget w1{"a"}, w2{"b"};
    if (!(w1 < w2)) return 4;                     // hidden friend (ADL)
    fx::box bx{3.5};                              // CTAD, deduction guide
    fx::boxes<int> v{fx::box<int>{1}};            // alias template
    static_assert(fx::size_of<double> == sizeof(double));
    static_assert(fx::boxable<int>);              // concept
    auto mb = fx::make_box(7);                    // constrained template
    if (fx::area(2, 3) != 6 || fx::area(1.0) != 3.0) return 5; // overloads
    fx::id_t id = 1;
    fx::legacy_t l = 2;
    static_assert(fx::answer == 42);
    using namespace fx::literals;
    if ((5_pt).x != 5) return 6;                  // user-defined literal
    if (fx::all::area(1, 1) != 1 || fx::aliases::widget{"z"}.name() != "z") return 7;
    if (fx::v1::counter != 5 || fx_c_api(1) != 2) return 8;
    std::unordered_set<fx::point> set{a};        // std::hash specialization
    if (!set.contains(a)) return 9;
    std::printf("fx consumer ok %g %d %d %u %d\n", bx.value, v[0].value, mb.value, id, l);
    return 0;
}
