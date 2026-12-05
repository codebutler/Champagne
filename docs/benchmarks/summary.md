| Workload | Engine | Runs | Process CPU, s | Wall, s | Steady busy CPU, s | Steady CPU, s | Steady wall, s | Latency median, ms | Latency p95, ms | Busy CPU vs native |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| calculator | native | 3 | 19.43 | 42.05 | 11.81 | 13.80 | 34.36 | 13.9 | 39.1 | 1.0x |
| calculator | wasm | 3 | 57.28 | 53.32 | 31.55 | 33.13 | 33.24 | 28.7 | 99.0 | 2.7x |
| cli-bc | native | 3 | 0.97 | 0.98 | — | — | — | — | — | 1.0x |
| cli-bc | wasm | 3 | 2.49 | 2.04 | — | — | — | — | — | 2.6x |
| cli-python | native | 3 | 1.55 | 1.57 | — | — | — | — | — | 1.0x |
| cli-python | wasm | 3 | 3.18 | 2.66 | — | — | — | — | — | 2.1x |
| fontbook-scroll | native | 3 | 9.73 | 18.86 | 2.13 | 2.23 | 11.19 | 19.9 | 458.3 | 1.0x |
| fontbook-scroll | wasm | 3 | 37.88 | 34.88 | 11.16 | 11.17 | 11.21 | 1971.2 | 3471.3 | 5.2x |
| textedit-resize | native | 3 | 6.09 | 26.01 | 0.75 | 0.84 | 19.47 | 251.5 | 540.5 | 1.0x |
| textedit-resize | wasm | 3 | 39.36 | 36.76 | 2.75 | 19.30 | 19.34 | 254.1 | 519.0 | 3.7x |
| textedit-typing | native | 3 | 118.95 | 149.12 | 109.91 | 113.46 | 142.40 | 14.3 | 37.2 | 1.0x |
| textedit-typing | wasm | 3 | 164.58 | 159.29 | 135.62 | 142.19 | 142.94 | 31.7 | 78.7 | 1.2x |
