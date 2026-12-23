# Crash runs

One client program wrote rows to each server and noted every confirmed request. `kill -9` ended the server at a
random time. After each restart the program read all rows and compared them with its list.

**This shows what happens after a crash of the process, not of the machine.** The system still writes its cache
to the disk after a kill. A power cut can do more damage, and nothing here says anything about it.

| | vecwell 0.1.0, commit 479a042 | qdrant 1.21.0 |
|---|---|---|
| Setting | durability "disk", the default | wait=true |
| The server was ended with | kill -9 | kill -9 |
| Ends while writing | 180 | 180 |
| Ends while opening | 20 | 20 |
| Confirmed requests | 50,586 | 73,575 |
| Rows compared, sum of all checks | 13,749,002 | 21,377,291 |
| Folders that could not be read after the restart | 0 | 0 |
| Of these, also not after one more restart | 0 | 0 |
| Confirmed rows that are missing | 0 | 0 |
| Rows with other content | 0 | 0 |
| Rows that are there twice | 0 | 0 |
| Deleted rows that came back | 0 | 0 |
| Rows that nobody wrote | 0 | 0 |
| Unconfirmed requests that are half there | 0 | 0 |
| Requests that the server refused | 0 | 0 |
| Seed | 11 | 11 |

This page covers vecwell and Qdrant. Crash runs of other products are not published yet.

## The machine

Apple M3 Pro, 11 cores, 18 GB, macOS 27, APFS. Other programs used it heavily during the runs. That changes how many
requests a server confirms, so **the numbers of requests say nothing about speed**.

## vecwell 0.1.0, commit 479a042: 0 cases in 180 runs

Repeat: `python -m bench.crash.run --product vecwell --kills 200 --seed 11 --work <empty folder> --out <new file>`

## qdrant 1.21.0: 0 cases in 180 runs

Repeat: `python -m bench.crash.run --product qdrant --kills 200 --seed 11 --work <empty folder> --out <new file>`
