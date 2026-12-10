"""PlatformIO pre-script: stamps the build with the project's git version.

platformio.ini of the firmware project:

    [env:esp32dev]
    extra_scripts = pre:${platformio.libdeps_dir}/${this.__env__}/NightMareNetwork/tools/nm-ota/platformio/nm_version_stamp.py

It writes $BUILD_DIR/nm_version/nm_version.h and puts it on the include path. No tracked file
changes. Needs git and nothing else.
"""
import inspect
import os
import sys

try:                                    # inside PlatformIO's SCons
    Import("env")                       # noqa: F821
except NameError:                       # imported for tests
    env = None

if env is not None:
    # SCons does not define __file__.
    here = os.path.dirname(os.path.abspath(inspect.getframeinfo(inspect.currentframe()).filename))
    sys.path.insert(0, os.path.join(here, os.pardir, "src"))
    from nm_ota import stamp
    from nm_ota.errors import NmOtaError

    try:
        out, version = stamp.write(env.subst("$PROJECT_DIR"), env.subst("$BUILD_DIR"))
    except NmOtaError as e:
        print("nm-version: no git version, the build keeps its own NM_FIRMWARE_VERSION (%s)" % e)
    else:
        env.Append(CPPPATH=[str(out)])
        print("nm-version: %s" % version)
