# Install and run

The product is one C++20 program, `valid` (in `cpp/`): the measurement
service with its built-in web UI, ST 2110 input and output,
file analysis and the generator. **Linux is the target**, with a plain network
card. It can also be built on Windows and macOS, but GitHub's checks run on
Linux only. How to start VALID at boot on Linux is under "Start at boot and
restart on failure"; what the network card needs is in
`deploy/linux/card/README.md`.

The retired Python code is kept, frozen, in `python_deprecated/`. It is only
needed to export the C++ acceptance vectors (see "Tests" below) and for the
old offline file tools. It is not part of the appliance.

## What you need

| | Windows | macOS | Linux |
|---|---|---|---|
| Compiler | Visual Studio 2022 or 2026 Build Tools, "Desktop development with C++" (includes CMake) | Xcode command-line tools (Apple clang) + CMake | GCC 11+ or Clang 14+, CMake ≥ 3.20 |
| ffmpeg / ffprobe on PATH | `winget install -e --id Gyan.FFmpeg` | `brew install ffmpeg` | `apt install ffmpeg` |
| Python 3.10+ (tests only) | `winget install -e --id Python.Python.3.12` | `brew install python` | `apt install python3-venv` |

`valid` needs ffmpeg for every file input: `valid run` with a file,
`valid analyze` and `valid generate`. The simulated network and the in-app
generator loopback do not.

## Build

```sh
git clone https://github.com/jreynolds67/valid-linux.git
cd valid-linux
cmake -S cpp -B build/cpp -DCMAKE_BUILD_TYPE=Release
cmake --build build/cpp --config Release -j
```

On Windows, run this from the "Developer PowerShell" of Visual Studio (a
plain PowerShell has no `cmake`); the binary is
`build\cpp\Release\valid.exe`.

## Run

```sh
build/cpp/valid run --config config/valid.loopback.example.json   # generator looped into the reader
# then open http://127.0.0.1:8080/
build/cpp/valid run --config config/valid.example.json            # a file input (edit the path)
build/cpp/valid run --config config/valid.st2110-loop.example.json # generator -> simulated network -> reader
build/cpp/valid analyze media/valid_ref_720p5994.mov --log         # one recording, summary
build/cpp/valid generate --offset-ms 12.5 out.mov                 # render the generator signal
build/cpp/valid --help
```

The README describes every command and config setting. Keep a local config
(for example `config/valid.mac.json`, git-ignored) for machine-specific
paths such as `generator.fonts_dir`.

The web UI binds to `127.0.0.1` by default. Set `web.host` to `0.0.0.0` to
reach it from the plant network: every browser there can then change the
settings, except the generator's, which have a password chosen in
Settings › Generator (see the README).

## Tests

The vector tests compare the C++ decoders with the frozen Python reference.
Export the vectors once (and again after a profile change):

```sh
python3 -m venv .venv && source .venv/bin/activate   # Windows: .\.venv\Scripts\Activate.ps1
pip install numpy scipy
python python_deprecated/tests/export_vectors.py     # -> build/vectors
```

With the reference clip in `media/`, the export needs ffmpeg 6.1.1, Ubuntu
24.04's own package, and refuses any other version: from version 8 on, ffmpeg
alters the picture and moves the Python reference (docs/FINDINGS.md, 6.25).
Only this export is bound to a version. `valid` reads the clip the same with
6.1.1 and 9.0.2.

Then:

```sh
ctest --test-dir build/cpp -C Release --output-on-failure
```

The tests need `ffmpeg` and `curl` on PATH. Tests that need the reference
media (`live_frames_*`, `glass_*` and part of `service`) skip when `media/`
is missing; vector tests skip when `build/vectors` is missing. CI
(`.github/workflows/ctest.yml`) runs the whole suite on Ubuntu 24.04
without media. **Run it with media before merging anything that changes
decoding or analysis.**

## Reference media

`media/` is git-ignored: the 720p reference is about 336 MB. Copy the files
in separately:

- `valid_ref_720p5994.mov`: the 720p59.94 VALID8 reference (vector export,
  `live_frames_*`)
- `VALID 1080P 16 channels.mov` and `... prores.mov`: 1080p re-renders
- `glass_ref.mov`, `Glass through camera.mov`: MatchBox Glass recordings
  (`glass_ref`, `glass_camera`)

## Running it all the time

### Start at boot and restart on failure

`valid run` keeps going through most faults on its own: a network input
that is missing at start or fails mid-run is re-opened every 5 s (the UI
shows NO_INPUT with the reason), a stalled input shows NO_INPUT within
2 s, and the log file rotates daily (see below). A crash or a killed
process still needs the OS to start it again.

#### Linux (Ubuntu 24.04)

`deploy/linux/install.sh` puts VALID in `/opt/valid` and runs it as the
systemd service `valid`, under a user of its own:

```sh
sudo deploy/linux/install.sh --config my.json   # the first time
sudo deploy/linux/install.sh                    # a newer build: configuration, page settings and logs stay
sudo deploy/linux/install.sh --remove           # no longer at boot; /opt/valid stays
```

Relative paths in the configuration are relative to `/opt/valid/config`, so
`../docs/profiles`, `../logs/valid.jsonl` and `../fonts` are right as they are in
the examples. To try it without a card:
`--config config/valid.st2110-loop.example.json`.

Only one `valid run` can run at a time on a PC, whoever starts it. While the
service runs, one started by hand says so and exits with code 3; the service is
not affected. To run one by hand, `sudo systemctl stop valid` first and
`sudo systemctl start valid` afterwards. A service started while the other copy
still runs tries again every 5 s, and takes over once that copy ends.

| | |
|---|---|
| Stop it on purpose (until the next boot) | `sudo systemctl stop valid` |
| Start it, or use an edited `/opt/valid/config/valid.json` | `sudo systemctl restart valid` |
| Is it running, how often did it start again | `systemctl status valid`, `systemctl show -P NRestarts valid` |
| Why it ended | `journalctl -u valid` |
| Back to the program before the last update | `sudo deploy/linux/install.sh --binary /opt/valid/valid.previous` |
| Change a service setting, such as the wait before a new start | `sudo systemctl edit valid` (an update keeps it) |

- It starts again 5 s after any end other than `systemctl stop`, without a
  limit on the number of times.
- It does not wait for the network, the time server, an NMOS registry or a
  card: the page is there at once, and VALID tries the others again itself.
- On a PC where somebody signs in as `valid`, the service's user is called
  `valid-service` instead, so that VALID doesn't run with that person's rights.
- The installer turns off suspend and hibernate, because Ubuntu Desktop can suspend a
  PC that nobody is signed in to. It also keeps Ubuntu's automatic
  updates from restarting VALID when they replace a library; the next start of
  VALID or the PC uses the new one.
- `log.stdout` is not used here. Set `log.file`, or no readings are kept.
- A program that hangs without ending is not started again.
- In the PC's BIOS, set it to power on after a power cut.
- With a network card in the configuration it also gets what that needs (memory,
  access to the card): [deploy/linux/card/README.md](deploy/linux/card/README.md),
  not tried on a card yet.

`sudo deploy/linux/test_install.sh` checks all this on a machine without
VALID, and removes it again. GitHub runs it when these files change.

#### Windows

Use Task Scheduler (it needs no extra software):

1. *Create Task…*, name it `valid`. Select **Run whether user is logged on
   or not** and **Run with highest privileges**.
2. *Triggers*: **At startup**, and a second one, **On a schedule**, **One
   time** with a start in the past, **Repeat task every 1 minute**,
   **Indefinitely**. The second brings VALID back after a crash.
3. *Actions*: **Start a program**. Program `C:\valid\valid.exe`, arguments
   `run --config C:\valid\config\valid.json`, start in `C:\valid`.
4. *Settings*: tick **If the task fails, restart every 1 minute**, attempts
   **999**; untick **Stop the task if it runs longer than**; set **If the
   task is already running** to **Do not start a new instance**.

Task Scheduler gives a task below-normal priority, which can drop frames
under load. Set it to normal in PowerShell (as administrator):

```powershell
$t = Get-ScheduledTask valid; $t.Settings.Priority = 4; Set-ScheduledTask -InputObject $t
```

Only one `valid run` can run at a time on a Windows PC. A second one, from
any folder, says so and exits with code 3; the running one is not affected.

The restart setting in step 4 covers a task that could not be started. On
the Dell PC (Windows 10) it did not bring VALID back after its process was
killed; the one-minute trigger did (Dec 22). To stop VALID on purpose,
**Disable** the task first, then **End** it.

**Live log window.** VALID started this way has no window of its own.
`cpp/tools/valid-live-log.ps1` follows the log file and prints it as readable
lines: a summary every 10 s, events, errors and channel changes. Copy it to
`C:\valid\live-log.ps1` and put a shortcut in the Startup folder
(`shell:startup`) to open it at sign-in:

```
powershell -NoProfile -ExecutionPolicy Bypass -File C:\valid\live-log.ps1 -Log C:\valid\logs\valid.jsonl
```

`-Log` must name the same file as `log.file` in the configuration; without it
the script follows `C:\valid\logs\valid-loopback.jsonl`, the log of the
loopback example. Closing the window does not stop VALID.

`valid run` exits with code 0 only when asked to stop (or when a file input
ends); any other exit is a failure. On a Mac, launchd (`KeepAlive`) does the
same.

### Log files

`log.file` (e.g. `logs/valid.jsonl`) is the live file. At the first line of
each new UTC day, or past `log.max_file_mb` (default 256), it is renamed to
`valid-YYYY-MM-DD.jsonl` and a new one started; rotated files older than
`log.retention_days` (default 30; 0 keeps all) are deleted. A busy 16
channel input writes about 160 MB a day. If the log cannot be written (a
full disk), the UI's event list and every status line say so
(`log_error`), and writing resumes by itself once there is room.

Offsets are taken from the RTP timestamps, never from the PC clock (spec §5.4),
so a delay in the operating system does not move a reading.

Nothing is calibrated yet (`K_cal`), so the UI shows readings as UNCAL: each row
shows its channel's raw reading.

## Retired Python tools (optional)

The old file workbench still works for reproducing earlier measurements:

```sh
pip install -e ./python_deprecated -e "./python_deprecated/filemode[gui]"
python python_deprecated/tests/test_offset_recovery.py               # ~2 min, synthetic
python python_deprecated/filemode/tests/test_profile_consistency.py  # needs media/
```

Run its commands (`valid-analyze`, `valid-synth`, `valid-characterize`,
`valid-gui`) after that install, or as `python -m filemode.<name>` from
`python_deprecated/`. The desktop GUI is retired, and the web UI replaces it.
