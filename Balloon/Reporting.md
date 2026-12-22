# Experimental Windows free page reporting

This opt-in prototype targets virtio balloon devices with inflate, deflate
and reporting queues at indices 0, 1 and 2. Hosts offering statistics or
free page hinting keep the existing driver behaviour. Test in disposable
Windows guests only.

## Configuration

Set DWORD values under
`HKLM\SYSTEM\CurrentControlSet\Services\BALLOON\Parameters` and restart
the balloon device. Set `PageReportingEnabled` to 1 to opt in. Set
`PageReportingOrder` to 0 through 10 for a minimum aligned range of
4 KiB times 2 raised to that order. The default is 9 (2 MiB). Invalid
orders disable reporting. Set the enable value to 0 to turn reporting off.

Every 100 ms of idle time the existing worker polls one outstanding report
and tries the next 8 MiB physical address window. It uses nonblocking MDL
allocations and skips low-memory periods. Orders 9 and 10 use the Windows
large-page cache, which may be empty. Only aligned ranges backed by the
allocated MDL are submitted. The device can discard these pages until it
completes the chain or is reset. No balloon target is changed.

The allocator can return previously reported pages or cause cache churn.
The driver has no view into the Windows free lists. A slow host may hold
one batch until reset. On device stop, `LastCompletedPages` records the
number of acknowledged 4 KiB pages observed by the worker, including
repeats. It excludes any last completion still pending at shutdown.

## Measurement

Use PowerShell 7 on the Windows host with a disposable 4 GiB Sandcastle
session, an elevated guest exec agent and this test driver already bound
to the virtio balloon PCI device. The script changes driver settings,
restarts the device and leaves reporting disabled. Run from Balloon:

```powershell
$session = 'balloon-lab'
$runner = Get-Content "$HOME/.sandcastle/sessions/$session/runtime/runner.json" -Raw | ConvertFrom-Json
./Measure-Reporting.ps1 -Session $session -SailorPid $runner.identity.pid -Orders -1,0,4,9
```

Order -1 is a disabled control. Each trial writes one byte per 4 KiB page
of a 1 GiB guest allocation and exits the process before measurement.
Compare the change in Sailor private working set and private commit with
the disabled control. The gross release counter can include pages that
are immediately backed again. Use fresh VMs and repeat trials for
performance comparisons. This smoke test reuses the same VM.
