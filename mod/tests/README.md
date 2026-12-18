# DLNA and OpenHome regression tests

Build both test programs in Release mode. Run the graph test with a private
PUBLIC directory so the synthetic disconnect stays out of the live log.
The Python tests create their own temporary directories and use loopback.
The Android simulation needs Python 3, NumPy, SoundFile and ffprobe on PATH.

```powershell
cmake --build build --config Release --target am_exclusive_graph_selftest am_exclusive_dlna_selftest
$savedPublic = $env:PUBLIC
try {
    $env:PUBLIC = (New-Item -ItemType Directory -Force build/graph-test-public).FullName
    & build/Release/am_exclusive_graph_selftest.exe
} finally {
    $env:PUBLIC = $savedPublic
}
python tests/dlna_buffer_test.py build/Release/am_exclusive_dlna_selftest.exe
python tests/dlna_android_test.py build/Release/am_exclusive_dlna_selftest.exe
```

The Android simulation holds the Play reply until it reads five seconds of
audio from a second GET. It checks decoded samples through the last frame,
manual skips, automatic transitions, format changes, and an overdeclared file
whose renderer reports three seconds of audio still to play. The source models
the software scheduler's requested tick period. Its timing measures the local
test receiver and does not predict a particular phone's time to audible output.

On a real phone compare the DLNA log fields `playReplyMs`, `first5sSentMs` and
`controlAndGetMs`. Check the main log for dropped frames and underruns. A
successful HTTP send alone cannot certify that a hardware renderer played
the last sample. Listen across boundaries with audio right up to both edges.

# WASAPI drain hardware regression probe

Build explicitly (the target is excluded from normal builds):

```powershell
cmake --build <build-directory> --config Release --target am_exclusive_drain_probe
<build-directory>\Release\am_exclusive_drain_probe.exe --run-on-default-device
```

This acquires the current default render endpoint in exclusive mode and sends
only silence. Stop other playback first. The device must support stereo packed
24-bit and 16-bit PCM at 192, 96 and 44.1 kHz. Unsupported formats are reported
as failures, not skipped. It is deliberately not registered as an unattended
CTest.

The 36 cases cover empty, partial and full terminal packets, source starvation,
pause/resume during drain, initially empty sources, and producer notifications
as well as polling. The source rejects any request after its terminal packet.
Each case requires clock-certified completion without underruns or errors.

Motivation: on a C-Media-based USB endpoint (Fosi Audio DA2120C), end-of-stream
drains that followed a source starvation wait timed out intermittently (3-4 of
the 36 cases per run, always `wait=1` cases). The device loses its event/clock
cycle when a packet is released into a stopped, previously run exclusive
stream: IAudioClock parks below the committed end-of-stream position and the
drain can only fault. Restarting the preserved endpoint queue before releasing
the next packet (with a readiness check first, so the restarted stream is
filled on the same wake) made all 36 cases pass repeatedly on the same
hardware.

These are transport/control tests. They do not establish audible correctness
or Apple Music lifecycle behavior.
