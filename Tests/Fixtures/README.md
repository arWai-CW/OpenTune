# ARA golden archive

`PreUpstreamAra.bin` is the raw host archive written by OpenTune at
`9e80367f9f7ffe23ea7640e1aad178554bbe3bed` (the first parent of the
PR #37 upstream merge). It contains one v10 record for `restore-mod-1`.
No production codec code or archive bytes were edited.

To reproduce, use that commit's `ARALifecycleContractTests` document scenario.
In `runArchiveRestoreStampRegression`, keep the original 9,600-sample, 48 kHz
mono source, initial Read and stamp, 64 frames of 220 Hz at hop 160 / 16 kHz,
440 Hz correction at frames [8,16), and erase at frames [32,40). Supply 64
energy values of 0.5. After applying the curve, apply 220 Hz notes at
[0.02,0.03), [0.08,0.16), [0.16,0.19) seconds, with a +12 semitone offset
on the middle note. Reset `HostArchiving::bytes`, call the SDK host's
`storeObjectsToArchive` with a filter selecting only `restore-mod-1`, and
dump the resulting memory block to disk before the fixture's normal save.

The current test restores the same record onto its original source to adopt
the archived F0, and onto a different source via the host's archive-ID map
to force stamp mismatch and reanalysis.
