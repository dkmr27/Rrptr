# Sets microReticulum's compiled-in log level from the one development switch,
# -DRRPTR_DEBUG_LOG, so it never has to be given twice:
#   with it     RNS_LOG_LEVEL_DEBUG (its debug messages compiled in)
#   without it  RNS_LOG_LEVEL_INFO
# -DRRPTR_TRACE_LOG as well raises it to RNS_LOG_LEVEL_TRACE (very verbose).
# The switch is looked for in build_flags (including platformio.local.ini) and
# in the PLATFORMIO_BUILD_FLAGS environment variable.

import os

Import("env")

flags = " ".join(env.GetProjectOption("build_flags", [])).split()
flags += os.environ.get("PLATFORMIO_BUILD_FLAGS", "").split()
debug = "-DRRPTR_DEBUG_LOG" in flags
trace = debug and "-DRRPTR_TRACE_LOG" in flags

if trace:
    level = "RNS_LOG_LEVEL_TRACE"
elif debug:
    level = "RNS_LOG_LEVEL_DEBUG"
else:
    level = "RNS_LOG_LEVEL_INFO"

env.Append(CPPDEFINES=[("RNS_LOG_LEVEL", level)])
