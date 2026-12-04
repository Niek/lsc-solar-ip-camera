"""Files shared by the 1K (Ingenic T23) and 2K (Anyka AK3918) SD payloads."""
from pathlib import Path
import tarfile
from typing import NamedTuple
from urllib.parse import quote

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
SCRIPTS = ROOT / "tools/src"
ONVIF_SOURCE = ROOT / "vendor/sources/onvif_simple_server.tar.gz"

COMMON_PROGRAMS = (
    "dropbearmulti", "onvif_cgi_httpd", "onvif_simple_server", "rtsp_server", "wsd_simple_server",
)


class Model(NamedTuple):
    arch: str
    name: str
    hardware: str
    hardware_id: str
    interface: str
    width: int
    height: int
    programs: tuple[str, ...]


MODELS = {
    "1k": Model("mipsel", "LSC Outdoor Camera", "Ingenic T23", "LSC-T23", "wlan0", 1920, 1080,
                COMMON_PROGRAMS + ("aic_filter", "onvif_notify_server", "patch_stone_main")),
    "2k": Model("armel", "LSC Solar 2K", "Anyka AK3918AV130", "LSC-AK3918", "iot0", 2304, 1296,
                COMMON_PROGRAMS + ("ak3918_keep_awake",)),
}


def install(root: Path, relative: str, data: bytes, mode: int = 0o644) -> None:
    target = root / relative
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(data)
    target.chmod(mode)


def install_script(root: Path, relative: str, script: str) -> None:
    install(root, relative, (SCRIPTS / script).read_bytes(), 0o755)


def install_common(root: Path, model: str, build_dir: Path, config: dict[str, int]) -> None:
    """Camera programs, SSH and ONVIF startup, and the settings the scripts source."""
    spec = MODELS[model]
    sources = [build_dir / spec.arch / "bin" / program for program in spec.programs]
    if any(not source.is_file() for source in sources):
        raise ValueError(f"Missing {model} camera build. Run ./tools/compile.sh {model} first.")
    for source in sources:
        install(root, f"custom/bin/{source.name}", source.read_bytes(), 0o755)
    install_script(root, "custom/scripts/start_ssh.sh", "start_ssh.sh")
    install_script(root, "custom/scripts/onvif.sh", "onvif.sh")
    settings = ("# Settings sourced by the startup scripts; written by tools/prepare_sd.py.\n"
                "# shellcheck shell=sh disable=SC2034\n")
    settings += "".join(f"{key}={value}\n" for key, value in config.items())
    install(root, "custom/config.sh", settings.encode("ascii"))
    copy_onvif_templates(root, model)


def configuration(model: str) -> str:
    spec = MODELS[model]
    scopes = "scope=onvif://www.onvif.org/Profile/Streaming\n"
    if model == "1k":
        scopes += "scope=onvif://www.onvif.org/Profile/T\n"
    config = f"""model={spec.name}
manufacturer=LSC
firmware_ver={spec.hardware_id}-stock-plus-local
hardware_id={spec.hardware}
serial_num={spec.hardware_id}
ifs={spec.interface}
port=8899
{scopes}scope=onvif://www.onvif.org/hardware/{spec.hardware_id}
scope=onvif://www.onvif.org/name/{quote(spec.name)}
user=admin
password=admin
adv_enable_media2=0
adv_fault_if_unknown=0
adv_fault_if_set=0
adv_synology_nvr=0
"""
    # The 1K firmware has a 640x360 encoder too (dump1.bs); advertise it once
    # it has been checked on a camera.
    profiles = [(spec.width, spec.height, "main_ch")]
    if model == "2k":
        profiles.append((640, 360, "sub_ch"))
    for index, (width, height, path) in enumerate(profiles):
        config += f"name=Profile_{index}\nwidth={width}\nheight={height}\nurl=rtsp://%s:8554/{path}\n"
        if model == "1k":
            config += "snapurl=http://%s:8899/snapshot.jpg\n"
        config += "type=H264\naudio_encoder=NONE\naudio_decoder=NONE\n"
    config += "ptz=0\n"
    if model == "1k":
        config += """events=3
topic=tns1:VideoSource/MotionAlarm
source_name=Source
source_type=tt:ReferenceToken
source_value=VideoSourceToken
input_file=/tmp/onvif_notify_server/motion_alarm
"""
    return config


def copy_onvif_templates(root: Path, model: str) -> None:
    templates = root / "custom/onvif"
    folders = ["device_service_files", "deviceio_service_files", "events_service_files",
               "generic_files", "media2_service_files", "media_service_files",
               "ptz_service_files", "wsd_files"]
    if model == "1k":
        folders.append("notify_files")

    with tarfile.open(ONVIF_SOURCE) as archive:
        for member in archive:
            path = Path(member.name)
            if member.isfile() and path.parts[0] in folders and ".." not in path.parts:
                target = templates / path
                target.parent.mkdir(parents=True, exist_ok=True)
                with archive.extractfile(member) as content:
                    target.write_bytes(content.read())
    if any(not (templates / folder).is_dir() for folder in folders):
        raise ValueError(f"Missing ONVIF templates in {ONVIF_SOURCE}")
    (templates / "onvif_simple_server.conf").write_text(configuration(model), encoding="ascii")

    for path in (templates / "device_service_files").glob("*.xml"):
        xml = path.read_text(encoding="ascii")
        for before, after in (("UsernameToken=\"false\"", "UsernameToken=\"true\""),
                              ("MaxUsers=\"0\"", "MaxUsers=\"1\""),
                              ("MaxUserNameLength=\"0\"", "MaxUserNameLength=\"32\""),
                              ("MaxPasswordLength=\"0\"", "MaxPasswordLength=\"64\"")):
            xml = xml.replace(before, after)
        path.write_text(xml, encoding="ascii")
    if model == "1k":
        path = templates / "notify_files/Notify.xml"
        xml = path.read_text(encoding="ascii")
        if 'xmlns:tns1="http://www.onvif.org/ver10/topics"' not in xml:
            xml = xml.replace('xmlns:tt="http://www.onvif.org/ver10/schema">',
                              'xmlns:tt="http://www.onvif.org/ver10/schema"\n'
                              '                   xmlns:tns1="http://www.onvif.org/ver10/topics">')
            path.write_text(xml, encoding="ascii")
    else:
        for path in templates.glob("*service_files/*.xml"):
            xml = path.read_text(encoding="ascii")
            updated = xml.replace('SnapshotUri="true"', 'SnapshotUri="false"')
            if updated != xml:
                path.write_text(updated, encoding="ascii")
