# Where the frame threads run: the host's CPU placement

A host CPU that is not homogeneous has clusters, and a thread that wakes for every frame runs
fastest on the fast ones. `gpu-host` has always given its frame threads the render priority
(`nice -8`) and pinned the ones it recognised to the performance cores, but the reading of the
clusters behind that pin was silent: on the CPUs whose layout it misread, the pin never
happened and nothing said so. This note is about the reading, what a phone's sysfs says, and
what a run's log shows. The code is `gpu/host/gpu_perf.hpp`, its test `tests/host/gpuperftest.cpp`.

Each change here is chosen by what the CPU does, not by its vendor: the placement is read from
the CPU's own `cpufreq` policies, so it applies to every heterogeneous CPU the host runs on.

## What the host places, and when

A frame crosses the host in stages, each on a thread that wakes for it:

| Thread, by its comm | Who it is |
| --- | --- |
| `reims-vgpu.wind` | the library's window draw (Linux truncates the comm at 15 bytes) |
| `m2v-submit`, `m2v-complete` | the library's submissions and their completions |
| `gpu-service` | the host's own service thread (the accelerator's interrupt work) |
| `display-link` | the display relay's |

The library's background shader compile pool shares the window thread's prefix
(`reims-vgpu.grap…`), so the names are matched as a list, not as a prefix of the process.
A frame's threads are placed:

- once as the host starts, after the device is up (`perf_.apply_placement()` in `start`, which
  runs once, before the listener accepts its first connection);
- once for `gpu-service`, as that thread starts: it is placed directly after the rename,
  independent of the scan's 500 ms wait, so a startup scan that saw the thread before it was named
  cannot leave it unplaced;
- and then on every `QueueCreate` that succeeds, which bursts when the guest's renderer starts.

The scan over `/proc/self/task` is what costs: a phone takes a few milliseconds to walk it, and
a burst of queue creations would pay that per queue for the same answer. So a full scan waits
500 ms after the last, the first always scans, and a thread that has taken the placement is not
asked again unless its TID now names a different thread.

## Reading the clusters

`/sys/devices/system/cpu/cpufreq/policyN/` holds one policy per cluster, each with
`cpuinfo_max_freq` (the cluster's top frequency in kHz) and `related_cpus` (every CPU of the
cluster). Two things about that reading decide whether a placement happens at all:

- `related_cpus` names the cluster, not what is online now. A mask holding an offline CPU is
  fine on its own — the kernel intersects it with what may run — but it is the wrong mask to
  log, and nothing of it may run is a refusal (`EINVAL`, e.g. an app whose cpuset the system
  server has narrowed). So the plan intersects the policies' CPUs with the CPUs this process may
  run on at all — `/proc/self/status`'s `Cpus_allowed_list` intersected with
  `/sys/devices/system/cpu/online`, since a cpuset keeps a bit for a CPU that has since gone
  offline — and drops a cluster with none left.
- A P set of every CPU is no placement: two syscalls a thread for a mask that goes stale when a
  CPU goes offline. A symmetric CPU has no P set, and neither has a CPU whose one faster cluster
  is offline.

The thresholds come from the speeds alone, once the clusters that may run are known:

| Condition | Reading |
| --- | --- |
| one cluster may run | no big.LITTLE: a thread runs as fast wherever the kernel puts it |
| the top speed is within a tenth of the slowest | a symmetric CPU (a tenth is the widest spread one cluster's own turbo bins have) |
| a cluster within a twentieth of the slowest | an efficiency cluster, left to the guest's own work |
| the rest | the performance cores, and where the frame threads are pinned |
| fewer than four of them | no pin: the stages wake together, and a set of two or three has them wait for each other |

## What a Snapdragon 8s Gen 4 says

The Redmi Turbo 4 Pro / POCO F7 (`onyx`, Xiaomi `25053RT47C`) has a Snapdragon 8s Gen 4,
SM8735: one Cortex-X4 at 3.21 GHz, three Cortex-A720 at 3.0, two A720 at 2.8 and two A720 at
2.02. Qualcomm's [product brief](https://www.qualcomm.com/content/dam/qcomm-martech/dm-assets/documents/Product-Brief-Snapdragon-8s-Gen-4.pdf)
gives the prime and performance bins; the four clusters' own speeds come from the phone's
`cpufreq` policies, which is why the placement is read rather than tabled.

Four policies span 2.035 to 3.21 GHz, so the P set is six of the eight cores: the prime core,
the three 3.0 GHz and the two 2.8 GHz A720s. The two slowest A720s stay for the guest's own
work. `tests/host/gpuperftest.cpp` (`sm8735()`) keeps that layout, and the plan it gives is

```
gpu-host: the CPU placement: the P set is 6 of the 8 CPUs that may run (2035 to 3210 MHz);
the frame threads get nice -8 on cpu 0-5
```

with the 2.02 GHz cluster offline (Android sometimes narrows an app's cpuset, and the two
slowest cores are the first to go) the 2.8 GHz cluster becomes the slowest that may run, and
the P set is the four cores above it:

```
gpu-host: the CPU placement: the P set is 4 of the 6 CPUs that may run (2800 to 3210 MHz);
the frame threads get nice -8 on cpu 0-3
```

The test's arrangement names each cluster's CPUs low to high, with the prime core on CPU 0, so
the numbers above are the CPUs of that arrangement. A phone may name them otherwise, and the
line prints the CPUs the policies gave, which is also exactly the mask the pin sets: nothing
about the placement assumes an order.

## What a run shows

The placement is logged whether or not it happens, so a run says which case it is:

- `the CPU placement: the P set is …` — the placement, with the CPUs and the speed range.
- `the CPU placement: none (…)` — no placement, and the reason in the same line: no `cpufreq`
  policy to read at all (a virtual CPU, a container, a kernel without cpufreq), no cluster that
  may run in this app's cpuset, one cluster, a symmetric CPU, or a P set under four.
- `the CPU placement: the affinity for <comm> (<errno>) on tid <n> was refused; the next scan
  tries it again` — the pin was refused (a narrowed cpuset, `EINVAL`), retried at each scan.
- `the CPU placement: the render priority for <comm> (<errno>) on tid <n> was refused; the next
  scan tries it again` — `setpriority` was refused (a process ceiling, `EPERM`), likewise retried.

Each of the two is logged at most three times, counted apart: a process whose ceiling refuses the
priority would otherwise spend the lines the affinity's refusal needs.

Read them with the frames a second the display logs
(`the display: N frames to the app in 1.00 s`), the way
[Frame rate on PowerVR C-Series](powervr.md) does: the same phone, the same temperature, two
runs alternating.

A log with no `the CPU placement:` line at all is a host whose build predates this reading, and
it is the state this change removes: the placement ran, failed silently, and nothing said why.
