"""PlatformIO extra_script: `pio run -t upload --upload-port <address-or-label>` flashes over MQTT.

platformio.ini of the firmware project:

    [env:esp32dev]
    upload_protocol = custom
    extra_scripts = post:path/to/nm_ota_upload.py     ; or the copy in lib_deps / the submodule
    custom_nm_board = ESP32 DevKitC                   ; optional label for the image (not checked)
    custom_nm_ns = turing                             ; optional: login profile (default profile otherwise)
    custom_nm_flags = --allow-downgrade               ; optional: extra nm-ota flash flags

It only builds the command line `nm-ota flash <port> <firmware.bin> ...` (nm-ota must be on PATH, or
named by the NM_OTA environment variable); packing, signing and the transfer are nm-ota's job, with the
profile and key from the user config dir. No credentials are read here.
"""
import os
import shlex
import shutil


def build_command(get_option, env_name, project_dir, upload_port, nm_ota=None, environ=None):
    """Return the shell command string. `get_option(name, default)` reads platformio.ini options."""
    environ = os.environ if environ is None else environ
    exe = nm_ota or environ.get("NM_OTA") or shutil.which("nm-ota") or "nm-ota"
    if not upload_port:
        raise ValueError("pass --upload-port <device address or label>")
    cmd = [exe, "flash"]
    ns = get_option("custom_nm_ns", "")
    if ns:
        cmd += ["--ns", ns]
    profile = get_option("custom_nm_profile", "")
    if profile:
        cmd += ["--profile", profile]
    board = get_option("custom_nm_board", "")
    if board:
        cmd += ["--board", board]
    cmd += ["--project-dir", project_dir, "--env", env_name, upload_port]
    quote = (lambda c: '"%s"' % c) if os.name == "nt" else shlex.quote
    line = " ".join(quote(c) for c in cmd) + ' "$SOURCE"'
    flags = get_option("custom_nm_flags", "")
    return line + (" " + flags if flags else "")


def _install(env):
    command = build_command(
        lambda name, default: env.GetProjectOption(name, default), env["PIOENV"],
        env.subst("$PROJECT_DIR"), env.subst("$UPLOAD_PORT"))
    env.Replace(UPLOADCMD=command)


try:                                    # inside PlatformIO's SCons
    Import("env")                       # noqa: F821
except NameError:                       # imported for tests
    pass
else:
    if env.subst("$UPLOAD_PROTOCOL") == "custom":      # noqa: F821
        _install(env)                                  # noqa: F821
