#include "fx/fx.hpp"
extern "C" int fx_c_api(int v) { return v + 1; }
namespace fx::v1 {
bool operator==(const point &a, const point &b) { return a.x == b.x && a.y == b.y; }
point operator+(point a, point b) { return {a.x + b.x, a.y + b.y}; }
widget::widget(std::string name) : name_(std::move(name)) {}
const std::string &widget::name() const { return name_; }
int area(int w, int h) { return w * h; }
double area(double r) { return 3.0 * r * r; }
int counter = 5;
} // namespace fx::v1
