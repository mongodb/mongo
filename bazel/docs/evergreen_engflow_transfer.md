# Measure Bazel traffic to EngFlow in Evergreen

MongoDB Server's Evergreen tasks measure Sodalite traffic around Bazel builds on verified Windows,
Linux, and macOS distros. This includes builds that prepare unit tests, resmoke tests, and burn-in
target generation. The project defaults are in `etc/expansions.default.yml`:

```yaml
engflow_transfer_build_sample_percent: "100"
engflow_transfer_verified_distros: >-
  amazon2023-arm64-latest-xlarge amazon2023.3-xlarge macos-15-arm64 ubuntu2204-arm64-m8g-4xlarge
  windows-2022-wsl2-xxlarge
engflow_elb_usd_per_gb: "0.006"
```

Bazel test and run phases are off by default. Set `engflow_transfer_sample_percent` on a task or
variant to override the default for all its Bazel phases. Use `0` to disable capture or `100` to
measure every execution. At lower rates, sampling is decided once per task ID and execution.

`engflow_transfer_verified_distros` lists exact Evergreen distro IDs separated by whitespace.
Sampled builds on other distros emit `unverified_distro` without starting a capture or reporting a
transfer charge. Override the list on a canary to verify a new image before adding it to the
default.

Set `engflow_elb_usd_per_gb` to an empty string for telemetry only. The default rate is the
[AWS us-east-1 NLB list price](https://aws.amazon.com/elasticloadbalancing/pricing/#Network_Load_Balancer)
when processed bytes determine the capacity charge. Set the rate for the charge you intend to
estimate. The task logs the transfer estimate separately and adds
`(sent bytes + received bytes) / 1,000,000,000 × rate` to its existing **EngFlow** cost row. The
worker-hour rate still describes compute. Repeated reports for one execution replace its combined
total, so they don't add the same capture more than once. Unsampled tasks retain their compute
estimate; the cost reporter never extrapolates an individual task from the sample rate. Resmoke
runners report their measured client traffic; existing virtual result tasks still report worker
spend separately.

The host must have Packet Monitor on Windows, or `tcpdump` on Linux and macOS. Linux also needs `ip`
from iproute2. Packet capture needs the host's existing capture permission or noninteractive access
to system `tcpdump` through `sudo`. Include `tcpdump` in the Linux build image. RHEL 8.8 remains
outside the rollout: the tested image had no `tcpdump`, and its configured repositories did not
provide the package.

Both backends count the original lengths of captured TCP packets for the addresses resolved for
`sodalite.cluster.engflow.com:443` when the capture starts. Linux and macOS stream short packet
snapshots from the routed interface to the counter. Windows uses a bounded, local 4 GiB Packet
Monitor trace. Windows allows 30 seconds to stop, convert, and count the trace; an incomplete
capture contributes no transfer cost. Evergreen teardown stops leftover sessions only when Packet
Monitor's trace path matches the task's capture. Only byte counts and status are exported. A missing
tool, insufficient permissions, packet loss, or a capped trace leaves the Bazel command's result
unchanged. For failed Unix captures, check the task log for worker errors and `tcpdump` statistics.

The measurement includes cache and remote execution traffic between the task host and Sodalite while
the command and its retries run. It includes packet overhead and may miss an address or route that
changes during a capture. AWS `ProcessedBytes` measures all traffic at the load balancer and remains
the source for its total.

In Honeycomb's `evergreen-agent` dataset:

1. Filter to `name = engflow_transfer` and `engflow.transfer.complete = true`.
2. Group by `evergreen.build.name`, `evergreen.task.name`, and optionally
   `engflow.transfer.backend`.
3. Select `SUM(engflow.transfer.total_bytes)`, `SUM(engflow.transfer.sent_bytes)`,
   `SUM(engflow.transfer.received_bytes)`, and `COUNT_DISTINCT(evergreen.task.id)`. Order by total
   bytes descending.
4. To rank individual executions, group by `evergreen.task.id` and `evergreen.task.execution`. Sum
   bytes across phases.

Check coverage with a second query: filter to `name = engflow_transfer` without the `complete`
filter, then use `COUNT` grouped by `evergreen.distro.id` and `engflow.transfer.status`. Include the
phase when comparing groups with different sampling settings. Report the share of emitted spans with
complete captures alongside the transfer totals, and compare with Evergreen task counts if
cancellations matter. A hard cancellation can prevent the capture from emitting a span.
