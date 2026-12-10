"""PlatformIO extra script: inject FIRMWARE_VERSION from the VERSION file.

Reads the project ``VERSION`` file (the same file used by
``scripts/make_release.py`` for the release artifact name) and defines the
``FIRMWARE_VERSION`` macro for the build. This keeps the version reported by
the firmware (Web UI ``/status``, LCD boot screen, Serial) in sync with the
release binary name and avoids manual drift in ``include/config.h``.

Wired up in ``platformio.ini`` via:

    extra_scripts = pre:scripts/pio_version.py
"""

import os

Import("env")  # noqa: F821  (provided by PlatformIO)

_version_file = os.path.join(env["PROJECT_DIR"], "VERSION")  # noqa: F821
_version = ""
try:
    with open(_version_file, "r", encoding="utf-8") as _fh:
        _version = _fh.read().strip()
except OSError:
    pass

if _version:
    # The value must reach the compiler quoted as a C string literal:
    #   -DFIRMWARE_VERSION=\"1.5.4\"
    env.Append(CPPDEFINES=[("FIRMWARE_VERSION", '\\"%s\\"' % _version)])  # noqa: F821
    print("[pio_version] FIRMWARE_VERSION=%s" % _version)
else:
    print("[pio_version] WARNING: VERSION file missing or empty; "
          "using fallback from include/config.h")
