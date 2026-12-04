"""ONVIF files and startup shared by the Ingenic and Anyka SD payloads."""
from pathlib import Path
import shutil
import tarfile
from urllib.parse import quote

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
ONVIF_SOURCE = ROOT / "vendor/sources/onvif_simple_server.tar.gz"

START_ONVIF = r'''start_onvif() {
    onvif_bin="$SD/custom/bin"
    onvif_root="$SD/custom/onvif"
    onvif_config="$onvif_root/onvif_simple_server.conf"

    if [ ! -x "$onvif_bin/onvif_cgi_httpd" ] ||
       [ ! -x "$onvif_bin/onvif_simple_server" ] || [ ! -f "$onvif_config" ]; then
        log "ONVIF files missing"
        return
    fi

    if [ "${3:-}" = motion ]; then
        mkdir -p /tmp/onvif_notify_server
        rm -f /tmp/onvif_notify_server/motion_alarm
        "$onvif_bin/onvif_notify_server" -c "$onvif_config" \
            -t "$onvif_root/notify_files" -p /tmp/onvif_notify_server.pid -f \
            >> "$LOGDIR/onvif_notify_server.log" 2>&1 &
    fi
    "$onvif_bin/onvif_cgi_httpd" >> "$LOGDIR/onvif_httpd.log" 2>&1 &

    # The interface or multicast can come up after the SD hook.
    (
        attempts=0
        while [ "$attempts" -lt 45 ]; do
            if ps | grep '[w]sd_simple_server' >/dev/null 2>&1; then
                exit 0
            fi
            "$onvif_bin/wsd_simple_server" -i "$1" -x "http://%s:8899/onvif/device_service" \
                -m "$2" -n LSC -p /tmp/wsd_simple_server.pid -t "$onvif_root/wsd_files" -f \
                >> "$LOGDIR/wsd_simple_server.log" 2>&1 &
            pid=$!
            sleep 3
            if kill -0 "$pid" 2>/dev/null; then
                exit 0
            fi
            attempts=$((attempts + 1))
            sleep 2
        done
        log "ONVIF WS-Discovery failed after retries"
    ) &
}
'''

MODELS = {
    "1k": ("mipsel", "LSC Outdoor Camera", "Ingenic T23", "LSC-T23", "wlan0", 1920, 1080, "main_ch"),
    "2k": ("armel", "LSC Solar 2K", "Anyka AK3918AV130", "LSC-AK3918", "iot0", 2304, 1296, "live"),
}


def configuration(model: str) -> str:
    _, name, hardware, hardware_id, interface, width, height, stream = MODELS[model]
    scopes = "scope=onvif://www.onvif.org/Profile/Streaming\n"
    if model == "1k":
        scopes += "scope=onvif://www.onvif.org/Profile/T\n"
    config = f"""model={name}
manufacturer=LSC
firmware_ver={hardware_id}-stock-plus-local
hardware_id={hardware}
serial_num={hardware_id}
ifs={interface}
port=8899
{scopes}scope=onvif://www.onvif.org/hardware/{hardware_id}
scope=onvif://www.onvif.org/name/{quote(name)}
user=admin
password=admin
adv_enable_media2=0
adv_fault_if_unknown=0
adv_fault_if_set=0
adv_synology_nvr=0
name=Profile_0
width={width}
height={height}
url=rtsp://%s:8554/{stream}
"""
    if model == "1k":
        config += "snapurl=http://%s:8899/snapshot.jpg\n"
    config += "type=H264\naudio_encoder=NONE\naudio_decoder=NONE\nptz=0\n"
    if model == "1k":
        config += """events=3
topic=tns1:VideoSource/MotionAlarm
source_name=Source
source_type=tt:ReferenceToken
source_value=VideoSourceToken
input_file=/tmp/onvif_notify_server/motion_alarm
"""
    return config


def copy_onvif(root: Path, model: str, build_dir: Path = BUILD) -> None:
    arch = MODELS[model][0]
    binary_dir = root / "custom/bin"
    templates = root / "custom/onvif"
    programs = ["onvif_cgi_httpd", "onvif_simple_server", "wsd_simple_server"]
    folders = ["device_service_files", "deviceio_service_files", "events_service_files",
               "generic_files", "media2_service_files", "media_service_files",
               "ptz_service_files", "wsd_files"]
    if model == "1k":
        programs.append("onvif_notify_server")
        folders.append("notify_files")
    sources = [build_dir / arch / "bin" / program for program in programs]
    if any(not source.is_file() for source in sources):
        raise ValueError(f"Missing {model} ONVIF build. Run ./tools/compile.sh {model} first.")

    binary_dir.mkdir(parents=True, exist_ok=True)
    for source in sources:
        target = binary_dir / source.name
        shutil.copyfile(source, target)
        target.chmod(0o755)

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
