# Local emulator testing

Run from PowerShell in the signed-in, unlocked Windows desktop. The scripts use Flutter on PATH and resolve the SDK from Android configuration, the project, or ADB on PATH. Use `-SdkRoot` when needed. An approved Codex run may be required for SDK caches, the emulator hypervisor, and access to the interactive desktop. Run the same commands in the VS Code terminal if approval is unavailable.

```powershell
.\tools\performance\check_environment.ps1
.\tools\performance\run_smoke_test.ps1 -Mode Launch
.\tools\performance\run_smoke_test.ps1 -Mode Performance -ReadSenderClipboard -DurationSeconds 30
```

`run_smoke_test.ps1` uses `Television_1080p` by default, checks the AVD and TV feature, and matches its discovered serial in both ADB and Flutter. It runs `flutter emulators --launch Television_1080p` only when that AVD is absent. Use `-AvdName`, `-Serial`, `-BootTimeoutSeconds`, `-StreamTimeoutSeconds`, `-BuildTimeoutSeconds`, and `-DurationSeconds` to configure a run. `Pixel_Fold` is excluded.

The script builds both apps in release mode. Android release signing uses the repo's existing local `android/key.properties` and referenced key. Use `-RefreshDependencies` for checkout setup or dependency refresh. Use `-SkipBuild` for a repeat with existing release artifacts. If MSVC reports STL1011 for the existing coroutine implementation, `-LegacyCoroutineToolset` passes the compiler's compatibility define for the Sender build process. When CMake reports different generators for an existing build directory and the current toolchain, set aside the generated Windows build directory before retrying.

### Streaming and performance

1. Run the entry point with `-Mode Stream` or `-Mode Performance`. In the Sender window, select a source display and the requested video profile, enter the printed TV IP and control port, then choose **Start**.
2. For performance, keep the standalone moving pattern visible on the selected source. Use `-PatternScreenIndex` to select a Windows screen or `-SkipPattern` for a different moving workload. Move the pattern clear of the Sender controls. Its frame numbers identify successive paint events in the test window.
3. When prompted near the end of a run with `-ReadSenderClipboard`, click the Sender's **Copy diagnostics** button. Alternatively, use `-SenderDiagnosticsFile` and save the copied text to that file. The sample must be from the measurement window and have the requested profile and streaming state.

The harness observes the first video output buffer released to the Android Surface before starting the measurement window. Receiver decode output, buffer release, and MediaCodec frame-rendered callbacks describe different pipeline stages. The existing Sender export supplies rolling capture callback, encode output, send, receive, decode output, and render callback rates when exposed. It also supplies frame intervals, Sender drop counters, encoder name, and recent errors. Logcat records receiver codec and errors when available. Physical display presentation FPS is unavailable. Use a physical TV to test real LAN, decoder hardware, display presentation, and display mode behavior.

The requested profile defaults to `Cinema1080p24`. The harness checks that the selected source exposes it and records the applied profile from the diagnostic snapshot. Use `-Profile` for other profiles supported by the source. `pr14-site-i18n` at `e8f8235` lacks Cinema and the export. `pr13-windows-speaker-mute` at `46f9393` contains both. The integration branch contains the PR13 application sources, so the default project root can build and test Cinema directly. Use `-ProjectRoot` to validate a different checkout.

### Repeated baselines

Use the same release artifacts, surface, display, and pattern for each trial. The following example assumes the release binaries for the specified revision have already been built in the separate source directory.

```powershell
.\tools\performance\run_smoke_test.ps1 -Mode Performance -SkipBuild -Profile Cinema1080p24 -WarmupSeconds 15 -DurationSeconds 60 -ReadSenderClipboard -BoundaryDiagnostics -SourceCommit (git rev-parse HEAD)
```

`-WarmupSeconds` starts after the first Surface release. `-BoundaryDiagnostics` prompts for a diagnostic copy at both measurement boundaries. The end prompt arrives three seconds before the measurement ends. Counter deltas require two samples from the same session and applied profile. The report records their actual separation independently of the full measurement duration. The app's FPS and interval values are rolling snapshots. Receiver counters in the Sender are forwarded periodically, so the receiver sample can lag the Sender snapshot by a reporting interval. Warnings are filtered to the observed Android wall-clock window.

`-SourceCommit` records the full commit SHA in the result and performance files. A Git checkout is checked against its HEAD. When using an archive with `-SkipBuild`, record the archive revision and keep the hashes of the exact APK, Sender executable, and Flutter AOT bundle used across the trials.

### Windows H.264 encoder modes

Windows Sender defaults to the Microsoft software H.264 encoder. Set the
process environment variable **PCTV_MIRROR_ENCODER_MODE** to **software**,
**auto**, or **hardware_required** before launching it. The performance
entry point accepts the same values through **-EncoderMode**. Start a new
Sender process when changing modes.

**auto** tries a compatible Media Foundation hardware encoder and falls back
to software when initialization fails for a software-compatible profile.
**hardware_required** surfaces initialization failures. A hardware error during
streaming ends the current session. A new session negotiates fresh codec
configuration and starts with an IDR. The 4K experiment retains its hardware
requirement and existing profile fallback.

For matched comparisons, use **-SkipBuild** with the same Sender executable
and Receiver APK. The optional **-SenderExecutablePath** and **-ReceiverApkPath**
parameters identify those exact artifacts. Inspect the requested/effective modes,
adapter, CLSID, verified settings and fallback reason in both boundary diagnostics.
For an initialization fallback test, launch **auto** with the process environment
variable **PCTV_MIRROR_TEST_FAIL_HARDWARE_ENCODER** set to **1**.

### Experimental Windows encoder input

Set **PCTV_MIRROR_ENCODER_INPUT_MODE** before launching Sender or pass
**-EncoderInputMode** to the smoke harness. **cpu** is the default for all
encoder modes. It uses the existing WGC staging readback and CPU BGRA-to-NV12
conversion. **gpu_auto** and **gpu_required** require **auto** or
**hardware_required** encoding.

- **gpu_auto** tries a D3D11 video processor and DXGI-backed NV12 samples on
  the capture adapter. If startup produces no valid GPU-encoded access unit, it
  restarts capture with CPU input and applies the requested encoder mode.
- **gpu_required** reports the failing operation and HRESULT if this path
  cannot start. In either GPU mode, a failure after streaming starts ends the
  session so the next negotiation can start with fresh codec configuration.

**PCTV_MIRROR_TEST_FAIL_GPU_INPUT=1** injects a GPU initialization failure.
Copy diagnostics shows the requested and effective input modes, adapter LUIDs,
accepted DXGI samples, application-level readbacks and copies, and NV12 pool
occupancy. Pool bytes are the logical NV12 payload capacity. D3D11 driver
allocation size, internal copies and encoder buffering are driver-dependent.
The GPU timing measures wall-clock submission through fence completion.
Hardware encoder latency measures accepted input through MFT output on the
Sender clock.

Compare **-EncoderMode hardware_required -EncoderInputMode cpu** with
**-EncoderMode hardware_required -EncoderInputMode gpu_required** using the
same release and Receiver APK. Use the same moving pattern, display and
refresh rate, fullscreen Surface state, audio configuration and trace settings
at each measurement boundary. **-FullscreenPattern** fills the selected
**-PatternScreenIndex** display with the moving pattern, fine text and color
bars for a controlled source. Set **-AdbForwardPort** to reuse a free host
port across runs with **-Network AdbForward**.

### Frame pacing traces

Add `-FramePacingTrace` to a Performance run built with PR16 or later. The harness saves `sender-pacing.csv`, `receiver-pacing.csv`, and `frame-pacing.json` after the session ends. Add `-ReadSenderClipboard -BoundaryDiagnostics` to obtain the applied profile and its long-gap thresholds. The Sender holds up to 98,304 events and the Receiver holds up to 65,536 events in memory for the opt-in session. Each app writes once on disconnect. The trace is unavailable if it fills or does not cover both measurement boundaries.

The boundary samples use Windows QPC and Android boot time. The reported ADB round trip and Android's 10 ms uptime resolution bound how precisely the windows can be aligned. FPS is the count divided by the duration on that device. Interval statistics use consecutive events inside the window. P50, P95, and P99 use nearest rank. Queue depth is sampled at enqueue. The Sender counts WGC coalescing before the limiter, intentional cadence skips, and downstream loss separately.

The Receiver reports Surface releases, codec render timestamps derived from callback data, and callback dispatch as distinct series. It also matches release PTS to any callback observed by trace end. Neither a missing callback nor the release count establishes physical display output. Latency in the trace is local to each app. A hardware display needs a separate presentation measurement.

Receiver arrival is observed when the app finishes reading and parsing a complete video message. The read duration includes socket wait and packet parsing. Decoder queue lock wait and the immediate Surface release call have separate local timings.

On compatible emulator versions, the harness also saves the recent video layer history reported by SurfaceFlinger. The compositor sample covers the available history at measurement end, which is typically a few seconds. The full-run rate remains available from the Surface release and callback traces.

### Network path

The implemented Sender takes a manually entered IPv4 address and port. The Receiver binds TCP on all interfaces and shows the guest IPv4 address. The current control messages, video and audio packets, and receiver feedback share that TCP connection. The mDNS service in the protocol design document is absent from the implemented path.

`-Network Auto` checks the guest TCP listener and tries direct Windows-to-guest TCP. When direct TCP fails, it allocates an ephemeral ADB TCP forward to the Receiver. Enter the returned loopback endpoint into the existing Sender UI. `-Network Direct` and `-Network AdbForward` select either path explicitly. The host probe opens and closes a TCP connection, so the Receiver may log an invalid JSON request before streaming starts. The receiver's first Surface release verifies video traversed the path. [Android Emulator network address space](https://developer.android.com/studio/run/emulator-networking-address)

The entry point gives its Sender process a local settings directory inside the run artifacts. It removes the forward it creates and closes its own Sender window after a stream or performance run. Launch-only mode leaves the apps available. Every mode leaves the emulator running. To send remote actions, pass `-RemoteKeys DPAD_DOWN,DPAD_UP` to the entry point or `install_receiver.ps1 -LaunchOnly`.

### Artifacts

Each run saves its command journal, JSON result, and text summary in a timestamped directory under `tools/performance/artifacts/`. After device selection it also attempts an Android screenshot and scoped Logcat. Performance runs record process CPU and memory when available, plus the identified in-window diagnostic sample. The Sender's CPU is a whole-window rate as a percentage of one logical core. The Receiver's CPU is a short guest `top` sample near the end, and its memory is PSS. The two memory values use different accounting methods. Artifacts can contain visible desktop content from the mirrored display.
