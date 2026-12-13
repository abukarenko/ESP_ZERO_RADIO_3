from pathlib import Path

Import("env")

key = Path(env.subst("$PROJECT_CORE_DIR")) / "radio-z3.ota"
# espota's debug mode prints all command-line options, including the password.
env.Replace(UPLOADERFLAGS=["--progress", "-i", "$UPLOAD_PORT",
                          "--auth=" + key.read_text(encoding="ascii").strip()])
