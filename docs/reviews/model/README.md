# The storage model

A small Python model of the storage design (log, flush, merge, purge, backup, open) on a simulated disk.
A review agent wrote it to find faults in `DESIGN.md` before any engine code existed. It is dense throwaway code and not part of the product. We keep it as evidence for the numbers in `plan-a2-storage.md` and D27.

| File | What it does |
|---|---|
| `m.py` | the model, with the text of draft 2 as default rules |
| `fixed.py` | the rules after the review: `python3 fixed.py base 20 1` (workload, seconds, first seed) |
| `off.py` | removes one rule at a time |
| `rot2.py` | damage after a clean state |
| `script_backup.py`, `script_drop.py` | two fixed examples |
| `lock3.py` | tests the `fcntl` lock on the real system |
| `lead_variants.py` | the final design with D27: `python3 lead_variants.py mine drops 20 1` |

The model shares its author's reading of the text. It proves nothing about the C++ code. The crash checker in `tests/` does that job.
