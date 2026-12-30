#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# run.sh VIEWER MASTER_FILE OUT - jfjoch_viewer on a virtual screen: it opens the file, goes to another image,
# analyses it, and ends when told to. OUT gets a picture of the screen after each step, for people to look at, and
# all of them in viewer.png. It fails when the viewer ends early, or when the diffraction image is the same after a step.
#
# Needs Xvfb, xauth, xdotool, dbus-run-session, gdbus and ImageMagick.
set -euo pipefail
if [[ -z ${VIEWER_TEST_INSIDE:-} ]]; then
    export VIEWER_TEST_INSIDE=1 HOME=/tmp/viewer-test       # its own settings; the name is in the pictures
    rm -rf "$HOME"
    mkdir "$HOME"
    # The window is 1200x900 where the screen has room for it, at 0,0 as there is no window manager
    exec dbus-run-session -- xvfb-run -a -s '-screen 0 1600x1000x24' "$0" "$@"
fi
viewer=$1 file=$(realpath "$2") out=$3
mkdir -p "$out"

# The pictures below one another, those before a failure too
trap 'rm -f "$out/old.png" "$out/new.png"; convert "$out"/[1-9]_*.png -append "$out/viewer.png" || true' EXIT
fail() { echo "FAILED: $*"; tail -20 "$out/viewer.log"; exit 1; }

# A picture of the screen once it no longer changes
picture() {
    local new=$out/new.png old=$out/old.png
    import -window root -crop 1200x900+0+0 +repage "$new"
    for _ in {1..60}; do
        mv "$new" "$old"
        sleep 2
        kill -0 $pid 2>/dev/null || fail "the viewer ended before '$1'"
        import -window root -crop 1200x900+0+0 +repage "$new"
        if [[ $(compare -metric AE "$old" "$new" null: 2>&1) == 0 ]]; then
            mv "$new" "$out/$1.png"
            rm "$old"
            echo "$1"
            return
        fi
    done
    fail "the screen does not come to rest at '$1'"
}

call() { gdbus call --session --dest ch.psi.jfjoch_viewer --object-path / --method "ch.psi.jfjoch_viewer.$1" "${@:2}"; }

# The diffraction image must differ between two pictures
changed() {
    local n
    n=$(compare -metric AE -extract 430x540+345+112 "$out/$1.png" "$out/$2.png" null: 2>&1) || true
    echo "$n pixels of the image differ between '$1' and '$2'"
    [[ $n -gt 500 ]] || fail "'$2' shows what '$1' did"
}

"$viewer" "$file" > "$out/viewer.log" 2>&1 &
pid=$!
sleep 6                                                 # the splash screen stays for 5 s
picture 1_opened

call LoadImage 700 1 > /dev/null
picture 2_image_701
changed 1_opened 2_image_701

call AnalyzeImage true > /dev/null
picture 3_analysed
changed 2_image_701 3_analysed

# A click on the empty status bar gives the window the keyboard
xdotool mousemove 600 885 click 1 sleep 1 key ctrl+q
for _ in {1..20}; do kill -0 $pid 2>/dev/null || break; sleep 1; done
rc=0
if kill -0 $pid 2>/dev/null; then kill $pid; fail 'the viewer does not end'; fi
wait $pid || rc=$?
[[ $rc == 0 ]] || fail "exit code $rc"
