"""Install the shared SSH server on either camera's SD payload."""
import shutil
from pathlib import Path

from sd_onvif import BUILD, MODELS, ROOT


def install_ssh(root: Path, model: str, build_dir: Path = BUILD) -> None:
    build = build_dir / MODELS[model][0] / "bin"
    for source, folder in [(build / "dropbearmulti", "bin"),
                           (ROOT / "tools/src/start_ssh.sh", "scripts")]:
        if not source.is_file():
            raise ValueError(f"Missing SSH build. Run ./tools/compile.sh {model} first.")
        target = root / "custom" / folder / source.name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        target.chmod(0o755)
