// A hand-written module for the fixture library, as a reference for
// cxx_make_module --compare: a subset of the generated names, plus one
// declaration of its own.
module;
#include <fx/fx.hpp>
export module fx;

export {
using ::fx_c_api;
}

export namespace fx::inline v1 {
using ::fx::v1::area;
using ::fx::v1::operator+;
using ::fx::v1::operator==;
using ::fx::v1::point;
} // namespace fx::inline v1

export namespace fx::literals {
using ::fx::literals::operator""_pt;
}

export namespace fx::extra {
inline int reference_only() { return 1; }
}

namespace fx::extra {
inline int not_exported() { return 2; }
}
