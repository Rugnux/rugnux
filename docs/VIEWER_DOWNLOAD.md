# Download the Jungfraujoch Viewer

`jfjoch_viewer` is a standalone desktop application, pre-built for Linux, macOS and Windows with
the Qt runtime included. The links point at the current release; the full list of what each release
ships is on its release page.

```{eval-rst}
.. jfjoch-downloads:: viewer
```

On Linux and Windows the viewer runs its embedded spot finding, indexing and integration on an NVIDIA
GPU if there is one, and on the CPU, at lower throughput, otherwise. The GPU needs the NVIDIA driver and
nothing else: driver 525.60.13 or newer on Linux, R580 or newer on Windows. The Linux viewer runs on a
V100 and everything newer, the Windows one on Turing (T4) and newer — see
[Release contents](RELEASE_CONTENTS.md#gpu-generations-and-the-nvidia-driver).

## After downloading

**Linux.** The archive has no top-level directory, so unpack it into a directory of its own, then
run the program from its `bin/`:

```
mkdir -p ~/jfjoch_viewer
tar xzf jfjoch_viewer-<version>-linux.tgz -C ~/jfjoch_viewer
~/jfjoch_viewer/bin/jfjoch_viewer dataset_master.h5
```

The archive also carries the desktop entry, icon and D-Bus service file under `share/`, which the
desktop picks up when the archive is unpacked into a prefix it searches, such as `/usr/local`. The
Linux repositories carry the viewer as the `jfjoch-viewer` package as well
([package repositories](REPOSITORIES.md)).

**macOS.** Open the disk image and drag `jfjoch_viewer` onto the *Applications* shortcut next to
it. The image is signed and notarized by Apple, so it opens like any other application. Apple
Silicon only; Intel Macs are not supported.

**Windows.** Run the installer. It replaces an installed CPU variant of an earlier release.

Then **File ▸ Open** a Jungfraujoch or NXmx master file, a `_process.h5` written by Rugnux, or any
frame of a miniCBF, marCCD or SMV sweep; **File ▸ Open HTTP** follows a live collection from a
running broker. [jfjoch_viewer](JFJOCH_VIEWER.md) is the manual, with a
[guided tour](JFJOCH_VIEWER.md#a-guided-tour) of the four views most people use.

## From source

The viewer builds on Linux, Windows (MSVC and CUDA) and macOS; Qt 6 is the one dependency that
has to be installed first, everything else is fetched by the configure. See
[Building from source on Windows](JFJOCH_VIEWER.md#building-from-source-on-windows) and
[on macOS](JFJOCH_VIEWER.md#building-from-source-on-macos); on Linux configure the full tree with
`-DJFJOCH_VIEWER_BUILD=ON` ([Deployment](DEPLOYMENT.md#install-jungfraujoch-image-viewer)).
