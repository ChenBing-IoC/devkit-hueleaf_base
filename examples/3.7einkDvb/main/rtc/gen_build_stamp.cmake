# Runs from a custom target on every build, so the RTC fallback timestamp is
# the time this image was linked rather than the time pcf8563.c happened to be
# compiled last (incremental builds would otherwise keep an old __DATE__).
# Default is local time; CMake has no LOCAL keyword.
string(TIMESTAMP NOW "%Y-%m-%dT%H:%M:%S")

file(WRITE "${OUT}" "/* Generated on every build; do not edit. */\n")
file(APPEND "${OUT}" "#define RTC_BUILD_STAMP \"${NOW}\"\n")
