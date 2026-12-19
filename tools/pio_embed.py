# Додатковий сценарій PlatformIO: перед збиранням вбудувати веб-меню.
import subprocess, sys, os
Import("env")  # noqa: F821
root = env.subst("$PROJECT_DIR")  # noqa: F821
subprocess.check_call([sys.executable, os.path.join(root, "tools", "embed_web.py")])
