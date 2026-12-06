# Raw measurement data

| File | Test | Reproduced by | Result |
| --- | --- | --- | --- |
| `t1_trace.csv` | T1: live stream, 50 records/s, 10 min, laptop central. Columns: `seq, timestamp_ms` (creation on the peripheral), `rx_ms` (receive on the central), records in the notification | `ackline-client --duration 600 --trace` | 30,319 records, no gaps; latency median 63 ms, p99 135 ms, max 308 ms |
| `t5_pass1.csv`, `t5_pass2.csv` | T5: MTU × interval × PHY, 20,000 records per run, two passes; requested and actual parameters (from the central's btmon capture) and throughput | `tests/t5_matrix.sh` | 8–59 kB/s; all files byte-identical |
| `phone_reports.csv` | P2–P5 and the phone fault series: one line per drain from the Android app (phone model, Android version, settings, counters, kB/s, SHA-256 match) | `tests/phone_bench.sh`, `tests/phone_fault.sh`, `tests/phone_soak.sh` | every SHA-256 equal to the journal's |
| `phone_reports_44col.csv` | S1, S2 (relay to the server, 6 Dec): the app's report lines in the current 44-column format (heartbeat and state columns added) | `tests/phone_bench.sh` + `tests/phone_fault.sh p2` / `tests/relay_faults.sh` | SHA-256 equal to the journal |
| `2026-12-06_window_mtu/` | Window × MTU matrix on the Pixel 7a (W = 128/256/512 × MTU 247/517, priority `high`, 5 runs per cell): `runs.csv` one line per run with HCI-level stalls, idle time and ACK wait (flagged runs included), `summary.json` per cell, `hci/` per-run statistics, `peripheral_logs/` (device addresses removed), `phone_reports.csv` the app's reports | `tests/phone_bench.sh`, `tests/phone_fault.sh p2`, `tools/hci_window_stats.py` | MTU 247 + W = 512: 38.9 kB/s; W = 128 costs 40.6 % at MTU 247 and 28.7 % at MTU 517; ACK wait 47–59 ms at both MTUs |
| `heartbeat_runs_2026-11-23.txt` | H1–H9 RESULT lines, laptop central and phone | `tests/heartbeat_h.sh` | all executed scenarios pass; H4b not run |
| `controller_reset_2026-11-22.txt.xz` | btmon text trace of a controller firmware reset that left advertising empty (device addresses replaced by `AA:BB:CC:DD:EE:0x`) | — (spontaneous) | led to periodic advertising re-registration |

Summary and interpretation: [docs/results.md](../docs/results.md). Binary
btmon captures (`.btsnoop`) are not published: they contain device addresses.
