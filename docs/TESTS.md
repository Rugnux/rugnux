# Tests

The unit and integration tests are written with [Catch2](https://github.com/catchorg/Catch2) and
collected into `tests/jfjoch_test`, except those that need a GPU (`tests/jfjoch_gpu_test`, below). Build and run it with:

```
make -j$(nproc) jfjoch_test
cd tests
./jfjoch_test                 # everything
./jfjoch_test "<test name>"   # one test case
./jfjoch_test "[tag]"         # by tag
```

`jfjoch_portable_test` holds the cases tagged `[portable]`: the results that depend on the architecture,
the compiler or the standard library (bitshuffle/LZ4, HDF5 read-back, CBF parsing, CPU spot finding, FFTW
indexing, gemmi MTZ/CIF). It is built in every configuration, the viewer- and rugnux-only ones included
(`make jfjoch_portable_test`), and is what the macOS and Windows CI jobs run.

In CI every Catch2 run also leaves a JUnit report. The job "Test results" puts them in one table on the page of the run, with
the failed checks and the slowest cases, and keeps the reports for 30 days (artifact `test-results`; `catch2` on Gitea).

The steps of the Linux jobs are scripts in `tools/ci/`, which both workflows call with the name of a step, so a job
can be run without a push:

```
tools/ci/local.sh                     # the job "Prerequisites": scorer tests, documentation, frontend, generated code, clients
tools/ci/local.sh nocuda              # the build without CUDA, in the build image of CI (needs docker)
tools/ci/local.sh linux               # the build that is shipped, with its checks; after "Prerequisites", whose pages it packs
tools/ci/local.sh aarch64             # the cross build of rugnux
tools/ci/prerequisites.sh docs        # one step of a job; each script lists its steps
BUILD=build-ci-linux tools/ci/unit_tests.sh shard <number of the CI run> <part, 1 to 4>    # a part of jfjoch_test in the order CI had
```

Windows, macOS, and the jobs that need a GPU, the data sets or a secret run only in CI.

`jfjoch_gpu_test` holds every case that needs a CUDA card: each GPU engine given the same input as its CPU
counterpart, and the behaviour of the card's memory and streams. Without a usable card they are skipped. Run
it in two parts, as the cases tagged `[fills-card]` take all the memory of the card:

```
make -j$(nproc) jfjoch_gpu_test
cd tests
./jfjoch_gpu_test "~[fills-card]"
./jfjoch_gpu_test "[fills-card]"
```

It ends with a table of what was compared, the largest difference found and the one allowed (0: the same bits). The
reason for each allowance is stated beside it in the source. A case tagged `[!shouldfail]` records a known difference
between the engines (`KNOWN` in the table): it turns red once they agree, and the tag is then removed.

There are also benchmark and hardware routines, each printing its own usage:

* `jfjoch_hdf5_test` to measure HDF5 dataset writing speed (single threaded). It doubles as the
  generator of the HDF5 files used by the external-software tests below.
* `jfjoch_lite_perf_test` to measure the CPU/GPU ("lite") analysis path - spot finding, indexing and
  optional file writing.
* `jfjoch_fpga_test` to test quality/performance of FPGA card(s) and software routines.

Out-of-space handling is covered separately by `jfjoch_hdf5_enospc_test`, run under the `enospc_shim`
`LD_PRELOAD` module that makes writes fail with `ENOSPC`.

In addition, tests are executed to verify that datasets written by Jungfraujoch are readable by
other MX software (see [Integration with MX data processing software](SOFTWARE_INTEGRATION.md)):
DIALS `xia2.ssx`, for each of the NXmx layouts: `tests/e2e/dials/run.sh <jfjoch_hdf5_test>`, in the image
`dials/dials`. The XDS read plugins, Durin and our own, are held to what the writer wrote, pixel by pixel and
without XDS: `tests/e2e/durin/run.sh <build dir>`. The CrystFEL fixtures in `tests/crystfel` are run by hand rather than in the pipeline.

## The broker as a client sees it

`tests/e2e/broker` starts the real `jfjoch_broker` on its mock of the FPGA card and drives it over HTTP with
the Python client generated from `broker/jfjoch_api.yaml`: it uploads images, collects them and compares the
HDF5 files with them pixel by pixel. No detector, FPGA or GPU is needed.

```
tests/e2e/broker/run.sh build/broker/jfjoch_broker build/writer/jfjoch_writer
WORK=/tmp/broker-tests tests/e2e/broker/run.sh <broker> <writer> -k tokens   # some tests; WORK is kept for the next run
```

It needs Python 3.12, java, wget and the network; with `JFJOCH_CLIENT=<wheel>` it takes that client, as CI does, and needs
neither java nor wget. The tests with a DECTRIS detector use port 80: they need root
or a system where `unshare -rn` works. Without them (or without the writer) tests are skipped.

A test is a function with the fixture `broker`: a broker in `Idle`, with `broker.api` (the generated client),
`broker.raw()` (plain HTTP, for what the client refuses to send) and three shortcuts:

```python
def test_distance_is_in_the_file(broker):
    broker.upload(random_module_images(n_images=2, n_modules=2))
    master = broker.collect(file_prefix="run", images_per_trigger=2, detector_distance_mm=150)
    with h5py.File(master) as f:
        assert f["/entry/instrument/detector/distance"][()] == pytest.approx(0.15)
```

`images.py` works out in numpy what an image must be. `test_refusals.py` takes the limits of every setting
from the YAML file. `test_zz_operations.py` fails if an operation of the YAML file is not used by any test.

`test_frontend.py` opens the web page of the broker in Chromium, without a screen: every page of the menu opens
without an error, a collection shows with its plot and preview image, and a setting changed on the page reaches the
broker. It runs with `JFJOCH_FRONTEND=<directory of the built frontend>` (`frontend/dist` after `make frontend`, or
`/usr/share/jfjoch/frontend` of the package); a failed test leaves `page.png`, what the page looked like.

## The viewer on a screen

`tests/e2e/viewer` runs `jfjoch_viewer` on a virtual screen (Xvfb): it opens a dataset, goes to another image and
analyses it over D-Bus, and quits from the keyboard. It fails when the viewer ends early or the diffraction image does
not change; `OUT/viewer.png` shows the screen after each step. CI runs it on PDB 9ZLO (Gitea: on the dataset of `tests/data`) and keeps the
picture with the run.

```
tests/e2e/viewer/run.sh build/viewer/jfjoch_viewer <master file> OUT
```

On Windows `tests/e2e/viewer/window.ps1` opens the dataset, checks that the window shows an image, and closes it.

## Judging a change to the analysis itself

The harnesses below run `rugnux` over stored datasets and score the result. Of the battery, CI runs on every
push the end-to-end test (`battery.py e2e`) and, on Gitea, the `ci` tier and the wrong-model null; the workflows
say which sets run where. Run the rest when a change plausibly moves merged results, not as a reflex. The public datasets the
pipeline is exercised on, and the DOI to cite for each, are listed in
[External test data](EXTERNAL_TEST_DATA.md).

* `tools/battery/battery.py` - the rotation battery, the one canonical way to judge a rotation
  change: public PDB depositions scored against the deposition, in-house standard crystals and
  no-crystal controls scored against XDS, and a local-only private arm. Its manifests, the run
  and compare protocol and the report are described in `tools/battery/README.md`. Each set runs
  once, with one command per arm; [Measuring Rugnux](RUGNUX_BENCHMARKING.md) explains the protocol,
  the REFMAC check and the timing benchmark, and how to take timings that compare.
* `tools/battery/still_battery.py` - the still battery: public serial (XFEL stills) datasets
  run with their deposition's cell and space group, each merge refined against the deposited model
  and reported beside the deposition's R-free, with rugnux's wall time and the input's I/O floor.
  See "The still battery" in `tools/battery/README.md`.
* `tools/battery/still/rugnux_stills_ab.py` - A/B comparison of argument sets on a fixed stills
  subset: what one change does to the merge, shell by shell. Takes its dataset list from outside
  the repository.
* `tools/battery/rugnux_anomalous.py` - the anomalous-peak-height arbiter, below.
* `tools/battery/anomalous_fixed.py` - the anomalous signal of two merges with the weights held fixed, below.

### The anomalous-peak-height arbiter

A change that touches **partiality** - a mosaicity estimator, a rocking-curve model, a background
change, anything that alters how partial reflections are weighted - cannot be judged by the
statistics we normally reach for:

| statistic | why it fails for this class of change |
|---|---|
| ISa, R_meas, error-model `b` | one measurement, not three; dominated by the low-resolution shells; not invariant to the uniform intensity rescale a partiality change produces |
| last-shell R_meas | moves with its denominator, i.e. the wrong way by construction |
| `rugnux --model` R-free | tracks its own zero-information floor, which moves ~22x more than R-free itself over the same sweep |
| per-shell agreement with `XDS_ASCII.HKL` | XDS never divides by partiality, so "divide less" moves us toward it mechanically; measured to put the optimum ~1.4x too low |

**Anomalous difference density at known scatterer sites** has none of these problems. It is read in
units of the map's own sigma, so a uniform intensity rescale cancels exactly, and it is referenced
to the structure rather than to another program's partiality model.

`tools/battery/rugnux_anomalous.py` measures it: `shelxc` + `anode -a` (CCP4) on each arm's merged reflections,
against a model that is placed **once** and then held fixed. It reports, per dataset, the mean site
height and the off-site noise floor, and, between arms, the **paired per-site** change.

```
# compare two arms (each a directory of <id>/<id>.hkl + .mtz)
tools/battery/rugnux_anomalous.py --config <table>.json  base=<dir-A>  test=<dir-B>

# a parameter scan: numeric labels turn the arms into a curve with a per-dataset optimum
tools/battery/rugnux_anomalous.py --config <table>.json \
    0.85='<scan>/{name}/s0p85.hkl' 1.00='<scan>/{name}/s1.hkl' 1.20='<scan>/{name}/s1p2.hkl'
```

An arm is a Rugnux output directory or a path template containing `{name}`. `--place` does the
one-off model placement, `--write-config-template` prints the config skeleton, and ANODE results
are cached under the config's `workdir` (a full 9-dataset x 11-arm scan takes under a minute).

**The gate.** A dataset counts only if its **reference arm** shows top peak > 1.5x the highest
off-site peak **and** at least 3 sites over 5 sigma. A dataset that fails is reported as
`EXCLUDED`, never as a zero - the difference between two noise measurements is not a measurement.

**Standing dataset set** (as of 1.0.0-rc.161): 8 datasets from 7 crystals - 114 site-measurements across the
datasets, 108 distinct sulfur sites - all judged on native sulfur signal.

**A change of the sigmas needs a judge that does not read them.** Rugnux's own anomalous numbers
(`ANOMALOUS_SCATTERER_MEAN_SIGMA`, the site heights, the battery's `anom_sigma` column) rise when the
merge's sigmas are merely made larger, with the intensities unchanged: French-Wilson shrinks a weak
amplitude by its sigma, which acts as a weight on the map, and the weighted map weighs by the sigmas
directly. So an error-model, rejection or merge-weight change is never judged on them. Nor is a
comparison with a baseline of 1.0.2 or older, whose map was unweighted
([`ANOMALOUS_SCATTERER_MEAN_SIGMA`](RUGNUX_REPORT.md)). Two judges do
not have the problem. ANODE (above) starts from the intensities. And
`tools/battery/anomalous_fixed.py` reads Rugnux's own weighted map with everything but the Bijvoet
intensity differences taken from the reference arm - the model, its phases, the weights and the
French-Wilson treatment (as a straight line per reflection) - so an arm whose sigmas changed and
whose intensities did not reads exactly as the reference:

```
tools/battery/anomalous_fixed.py --runs <baseline run> <new run> [--only a,b]   # two battery runs
tools/battery/anomalous_fixed.py <reference prefix> <arm prefix> [...]          # any rugnux outputs
```

It needs no CCP4 and no configuration, takes under a second per set, and works on every set with a
placed model; the arms must share space group and indexing.

| crystals | space group | photon energy | sites each |
|---|---|---|---|
| 2 | P4<sub>1</sub>2<sub>1</sub>2 | 12.4, 16.0 keV | 18 |
| 2 (lysozyme) | P4<sub>3</sub>2<sub>1</sub>2 | 13.0, 5.0 keV | 27 |
| 3 (4 datasets - one crystal contributes two energies) | cubic, I-centred | 13.0, 6.0, 5.0, 5.0 keV | 6 |

Report `n` as crystals, not datasets: two energies of one crystal are not two independent votes,
and the tool prints both counts for that reason.

**Traps this tool encapsulates:**

1. **The phasing space group comes from the config, never from the merged file.** I23 and
   I2<sub>1</sub>3 have identical systematic absences (I-centring already forces the screw
   condition), so no data can separate them, and phaser's automatic space-group test only tries
   the *enantiomorph* - which for I23 is itself. Phasing an I-centred cubic case in the I23 that
   both Rugnux and XDS report gives TFZ 7-11 where the other member gives 30-50, and drops the mean
   site height by a factor 3-10 - enough to make four good datasets look signal-free. Thirteen
   classes of chiral space group are indistinguishable this way; `--place` tries every member of
   the class and reports each one's LLG/TFZ.
2. **Place the model once, from a reference arm, and reuse it unchanged.** Re-phasing per arm lets
   the model move and contaminates the comparison. Refining the placed model against the dataset's
   own amplitudes is allowed (it lifts the peaks another 4-10%) as long as the *same* refined model
   is then used for every arm.
3. **The gate and the measurement must use the same model.** Gating on one model and scoring the
   curve with another silently changes which datasets are in the set.
4. **The off-site floor skips special positions.** A peak on the cell origin is a ripple of the
   calculated phases, not a sample of the background; leaving it in inflates the floor by several
   sigma and can turn a passing dataset into a failing one. Such peaks are reported in their own
   `spec` column rather than dropped silently.

**Reading the result.** Judge the paired per-site change, with its standard error, pooled over
*crystals*. A per-dataset optimum whose arm does not beat the reference on the paired test is
flagged `not significant vs ref` and must not be quoted as a preference; so must one sitting on the
edge of the scanned grid (`grid edge`) - extend the grid instead.

