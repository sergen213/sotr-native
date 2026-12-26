import asyncio
import os
from pathlib import Path
import signal

import decky


class Plugin:
    async def install(self) -> str:
        if os.geteuid() == 0:
            return "Run SOTR Native as the Steam user, not root."

        root = Path(decky.DECKY_PLUGIN_DIR)
        installer = root / "bin" / "SOTR-Native-Installer-x86_64.AppImage"
        if not root.is_absolute() or installer.parent.is_symlink() or installer.is_symlink() or not installer.is_file():
            return "Installer missing or invalid. Reinstall the SOTR Native plugin ZIP."

        # Don't pass the loader's private library paths to the AppImage.
        env = {
            "HOME": decky.DECKY_USER_HOME,
            "USER": decky.DECKY_USER,
            "PATH": "/usr/bin:/bin",
            "LANG": "C.UTF-8",
            "APPIMAGE_EXTRACT_AND_RUN": "1",
        }
        try:
            proc = await asyncio.create_subprocess_exec(
                installer, "--decky-install", cwd=root, env=env, start_new_session=True,
                stdin=asyncio.subprocess.DEVNULL, stdout=asyncio.subprocess.DEVNULL,
                stderr=asyncio.subprocess.PIPE,
            )
        except OSError as exc:
            return f"Could not start the bundled installer: {exc.strerror}."
        try:
            _, stderr = await asyncio.wait_for(proc.communicate(), timeout=180)
        except asyncio.TimeoutError:
            # Extraction can leave an installer child running in the same session.
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            await proc.wait()
            return "Installation timed out. Check that the game drive is mounted."
        if proc.returncode:
            lines = stderr.decode(errors="replace").strip().splitlines()
            return lines[-1][:400] if lines else "The installer exited without completing."
        return ""
