# Physical validation · 2026-12-07

Action 3225729 with Anyka AK3918AV130, SC3332, Linux 4.4.302-cip94,
stock SDK V0.10.01 and VENC adapter V2.0.08. All tests used the
existing hardware owner and RTSP server.

| Check | Observed result |
| --- | --- |
| Lightweight owner helper | 66,732 bytes in the original successful ARMv5TE build. ARM926 guest fixture verified 15 → 25 → 15, with exact cache readback and thread detach. |
| Live encoder-only apply and rollback | Both stock setter calls returned zero. The same main-channel descriptor and owner were retained. GOP 30 and both bitrate fields 2,048 kbit/s remained unchanged. |
| Fresh RTSP SPS after encoder-only apply | Four SPS readings gave 25 fps. VUI `num_units_in_tick=1`, `time_scale=50`, `fixed_frame_rate_flag=0`. The restore call and an independent cache read both confirmed 15 fps afterward. |
| Complete sensor + encoder run | Both sensor levels 25 fps, raw exposure limit 1,354, unchanged AE bytes. Encoder 25 fps, 2,048/2,048 kbit/s and GOP 30. Fresh RTSP advertised nominal 25 fps at 2304×1296 H.264. |
| Actual output | ISP and VI 24.898 fps, VENC completions 24.882 fps over 63.460 s camera uptime. RTSP decoded 1,581 frames over 63.433 s of stream timestamps, 24.908 fps. Receipt rate was 24.914 fps per camera-time window and 23.990 fps over 65.904 s on the workstation monotone clock. |
| Errors and memory | `miss_irq_enc` values were 5, 5, 5, 5, 5. Bridge drops and other sampled VENC error counters did not increase. No decoder warnings. Available memory was 3,412 KiB before sensor apply, at least 3,196 KiB during capture, and 3,512 KiB at the final check. |
| Final state | Exactly matching live 25 fps ISP and encoder readback. `TracerPid=0`. The camera continued serving the 25 fps configuration after the temporary diagnostics were removed. |

The measurements above were obtained on the contributor's physical camera
with the original trial harness. The upstream-specific RTSP listener discovery
and host integration have not yet been rerun on a physical camera using this
repository's toolkit. Ten offline tests exercise the ISP wire exchange, exact
rollback and listener discovery. The adapted ARM build and live integration
remain to be checked. These results do not establish battery runtime,
long-term stability or compatibility with other firmware builds.
