"""Keep the radio's OTA credential outside the checkout and firmware logs."""
import hashlib
import os
from pathlib import Path
import secrets

Import("env")

key = Path(env.subst("$PROJECT_CORE_DIR")) / "radio-z3.ota"
if not key.exists():
    if env.subst("$PIOENV") == "esp32s3zero_ota":
        raise RuntimeError("Missing radio-z3.ota. Restore the key or build and flash over USB first.")
    with os.fdopen(os.open(key, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), "w") as out:
        out.write(secrets.token_hex(24))

password = key.read_text(encoding="ascii").strip()
if not password or any(c not in "0123456789abcdef" for c in password):
    raise RuntimeError("Invalid radio-z3.ota")
digest = hashlib.md5(password.encode("ascii")).hexdigest()
env.Append(CPPDEFINES=[("RADIO_OTA_HASH", '\\"' + digest + '\\"')])
