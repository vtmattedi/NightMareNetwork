"""One error type for everything the tool reports, plus the receiver's error enum in words."""

# docs/architecture/ota.md "Errors"
ERROR_TEXT = {
    "busy": "the board already has an OTA session or is on probation (cancel it, or confirm/rollback)",
    "unavailable": "the board has no OTA support: the firmware lacks the service or has a single application slot",
    "unsupported_target": "the board accepts only 'app' images",
    "wrong_chip": "the image was built for another chip",
    "wrong_board": "old firmware (before 2026-12-08) checks the image label: pack with --board set to the device's /info ota.board",
    "older_version": "the image is older than the running version (use --allow-downgrade)",
    "dirty_image": "the image was built from uncommitted changes (use --allow-dirty)",
    "too_big": "the image does not fit the board's inactive application slot",
    "bad_manifest": "the board could not parse the manifest",
    "bad_signature": "the manifest signature is not valid",
    "unknown_key": "the board does not trust the signing key (see NM_OTA_TRUSTED_KEYS)",
    "session_mismatch": "the command named a different session than the one on the board",
    "hash_mismatch": "the received image does not match its SHA-256",
    "flash_error": "the board failed to write the image to flash",
    "stalled": "the transfer stalled and the board dropped the session",
    "cancelled": "the session was cancelled",
    "self_test_failed": "the new image failed its self-test and was rolled back",
    "not_ready": "the command does not fit the board's current OTA state",
    "bad_args": "the board rejected the command arguments",
    "no_clock": "the board has no valid clock, so it cannot schedule a commit",
}


class NmOtaError(Exception):
    """A failure the user should read; `code` is the receiver's error code when there is one."""

    def __init__(self, message, code=None, exit_code=1):
        super().__init__(message)
        self.code = code
        self.exit_code = exit_code


def from_code(code, extra=""):
    text = ERROR_TEXT.get(code, "unknown receiver error")
    msg = "%s: %s" % (code, text)
    if extra:
        msg += " (%s)" % extra
    return NmOtaError(msg, code=code)
