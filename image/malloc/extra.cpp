// What scudo wants besides its own sources.
extern "C" __attribute__((visibility("hidden"))) const char *__scudo_default_options() { return ""; }
