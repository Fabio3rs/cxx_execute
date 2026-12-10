// Each line names something the module must not export.
import fx;
int internal_static() { return fx::helper(); }
int implementation() { return fx::detail::impl(); }
int internal_const() { return fx::hidden_constant; }
int macro() { return FX_VERSION; }
