# Solr+Luxir and Elasticsearch

Full corpora from the Elasticsearch Rally tracks, one engine at a time, both through the same adapter. Elasticsearch numbers below are the 2 Dec 2026 run. Solr numbers are a 7 Dec 2026 rerun of the same tracks on the optimized codec, searched on that day's unmerged index. The two engines were not started together on 7 Dec. The appendix keeps earlier writeups. Do not cite the appendix against these tables. Steps to repeat the races are in [INSTRUCTIONS.md](INSTRUCTIONS.md).

Machine: 12 cores, 31 GiB RAM, NVMe, Linux 6.8. Elasticsearch 9.5.6. Solr 11.0.0-SNAPSHOT with the Luxir codec (`libluxir_lucene.so`). Heap 8 GB. Rally 2.13.0, pipeline `benchmark-only`, target `127.0.0.1:19200`. One shard, zero replicas, `refresh_interval` -1, eight clients, no target throughput. Bulk error rate was 0 on every race in the indexing table, and the document counts are the track counts.

Indexing time is the slowest of the eight `index-append` workers in `~/.rally/logs/rally.log`. It does not include decompression, refresh, or force-merge. Docs/s is the document count divided by that unrounded time. Times in the table are rounded to 0.1 s. Rally's mean throughput is not used.

Elasticsearch requests are proxied. Solr requests are translated in the adapter. Geonames, NOAA, HTTP logs, PMC, and StackOverflow use an 8-process translator. Geopoint builds its JSON in a 4-process pool. The direct geonames row has no adapter.

Every indexing race in the table was `index-only` and was left unmerged. Nothing was force-merged. Solr has fewer segments than Elasticsearch on every corpus. Search times are for those segment counts. Solr `ramBufferSizeMB` was 4096 for geonames, geopoint, and NOAA, 1024 for PMC, and 512 for HTTP logs and StackOverflow.

## Indexing

| Corpus | Documents | ES time | ES docs/s | Solr time | Solr docs/s | Solr / ES |
|---|---:|---:|---:|---:|---:|---:|
| Geonames | 11,396,503 | 137.9 s | 82,653 | 136.1 s | 83,727 | 0.99× |
| Geonames, direct 1M | 1,000,000 | 12.011 s | 83,257 | 9.815 s | 101,882 | 0.82× |
| Geopoint | 60,844,404 | 252.9 s | 240,563 | 178.8 s | 340,358 | 0.71× |
| NOAA | 33,659,481 | 376.0 s | 89,524 | 402.3 s | 83,665 | 1.07× |
| HTTP logs | 247,249,096 | 1,799.2 s | 137,424 | 1,696.1 s | 145,777 | 0.94× |
| PMC | 574,199 | 819.3 s | 701 | 236.3 s | 2,429 | 0.29× |
| StackOverflow | 36,062,278 | 1,662.3 s | 21,695 | 576.3 s | 62,578 | 0.35× |

The direct row is the first 1,000,000 geonames documents, measured on 13 Nov 2026 with prebuilt batches and eight clients. Its docs/s are the recorded rates, 83,257 and 101,882. It is not part of either Rally run above.

| Corpus | ES race (2 Dec) | Solr race (7 Dec) |
|---|---|---|
| Geonames | `52861533` | `7b0ba9d5` |
| Geopoint | `75417eea` | `27461ed5` |
| NOAA | `41120ce8` | `9c9b622d` |
| HTTP logs | `7ab38777` | `7bcc1283` |
| PMC | `6413b6dc` | `f86bcc34` |
| StackOverflow | `2a64a180` | `3460fdd7` |

Geonames was the full file (`ingest_percentage` 100), not the track's default 1% slice. Elasticsearch indexed NOAA faster than Solr. Solr indexed the other five corpora faster. PMC and StackOverflow are the large indexing wins. Geonames is inside 2%.

## Index size

Bytes are from the indexing races above, after that race finished. Elasticsearch figures are Rally `store_size` and `segment_count`. Solr figures are the core `sizeInBytes` and segment count read before the index was deleted. Both sides are unmerged. Solr fields in these runs are `stored=false`. Elasticsearch stores `_source`. Solr also has fewer segments, which makes an index smaller on its own.

| Corpus | ES bytes | ES B/doc | ES segments | Solr bytes | Solr B/doc | Solr segments |
|---|---:|---:|---:|---:|---:|---:|
| Geonames | 4,142,074,481 | 363.5 | 36 | 2,826,134,449 | 248.0 | 10 |
| Geopoint | 4,218,094,734 | 69.3 | 26 | 2,492,021,988 | 41.0 | 9 |
| NOAA | 6,896,300,768 | 204.9 | 26 | 3,860,660,962 | 114.7 | 12 |
| HTTP logs | 21,640,755,187 | 87.5 | 86 | 15,325,169,842 | 62.0 | 21 |
| PMC | 29,188,950,945 | 50,834 | 54 | 9,990,398,211 | 17,399 | 12 |
| StackOverflow | 35,555,641,598 | 986.0 | 62 | 15,485,145,311 | 429.4 | 27 |

An earlier single-segment geonames breakdown (stored fields on) was 2.86 GB for Elasticsearch and 5.32 GB for Solr+Luxir. That pair is in the appendix. It is not the size of the indexes in the table above.

## Searches

Solr searches ran on the 7 Dec indexes. Elasticsearch searches are the 2 Dec races on that day's indexes. Latency is the 50th percentile and throughput is Rally's mean over 30 seconds with eight clients, 10 seconds of warmup, and `track_total_hits: true`. A result near 5.5 ms and about 1,000–1,200 ops/s is the adapter's floor for eight clients. It is not an engine latency. Query error rate was 0 on every operation below.

### Geonames

Unmerged. Elasticsearch 36 segments, Solr 10. Races `04290dd2` and `b0211516`. Hits match. Every search, including the sorts, is on the adapter floor.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | Hits | Faster |
|---|---:|---:|---:|---:|---:|---|
| match-all | 5.79 | 5.37 | 1,029 | 1,192 | 11,396,503 | floor |
| term `country_code.raw:AT` | 5.87 | 5.47 | 1,171 | 1,231 | 46,502 | floor |
| phrase `name:"Sankt Georgen"` | 6.28 | 5.54 | 1,102 | 1,249 | 58 | floor |
| population desc | 6.56 | 5.63 | 1,058 | 1,232 | 11,396,503 | floor |
| population asc | 5.98 | 5.49 | 1,176 | 1,270 | 11,396,503 | floor |
| geonameid desc | 6.61 | 5.76 | 1,086 | 1,215 | 11,396,503 | floor |
| geonameid asc | 6.39 | 5.83 | 1,107 | 1,210 | 11,396,503 | floor |

Direct single-client measurements from 13 Nov, no adapter, are in the appendix. They are not this index.

### Geopoint

LatLonPoint, unmerged. Elasticsearch race `d82067bb` (26 segments). Solr race `11dd23ac` (9 segments). Hits differ by 1–3 documents. Solr is faster on all four.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | ES hits | Solr hits | Faster |
|---|---:|---:|---:|---:|---:|---:|---|
| bbox | 171.9 | 62.3 | 39.0 | 124 | 12,416,674 | 12,416,671 | Solr |
| distance 400 km | 76.7 | 42.7 | 93.3 | 184 | 3,095,669 | 3,095,668 | Solr |
| polygon | 117.5 | 97.0 | 63.2 | 80.8 | 11,541,602 | 11,541,601 | Solr |
| distance sort | 6,701 | 3,231 | 1.04 | 2.24 | 60,844,404 | 60,844,404 | Solr |

### NOAA

Unmerged. Elasticsearch 26 segments, Solr 12. Races `3fa39666` and `f98d6d66`. Hits match. Solr is faster on all eight.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | Hits | Faster |
|---|---:|---:|---:|---:|---:|---|
| TRANGE 0..30 | 124.8 | 14.4 | 54.9 | 458 | 11,657,335 | Solr |
| TRANGE -20..-10 | 31.7 | 13.5 | 239 | 547 | 1,097,836 | Solr |
| 0..30 AND JA | 21.5 | 17.9 | 305 | 417 | 75,662 | Solr |
| -20..-10 AND JA | 24.3 | 14.6 | 310 | 512 | 859 | Solr |
| -20..-10 AND US | 51.9 | 25.5 | 146 | 307 | 724,681 | Solr |
| 0..30 AND US | 281.3 | 19.9 | 28.0 | 389 | 7,985,222 | Solr |
| -20..-10 OR JA | 56.3 | 27.4 | 126 | 283 | 1,259,847 | Solr |
| 0..30 OR JA | 256.0 | 30.5 | 31.0 | 263 | 11,744,543 | Solr |

### HTTP logs

Unmerged. Elasticsearch 86 segments, Solr 21. Races `26ea49c6` and `8be76a7a`. Hits match on all eleven. The wide timestamp range is 6.1 ms against 948 ms. Sorts are on the adapter floor. An older force-merged Elasticsearch measurement of 16.8 s for that wide range is a different index and is not this comparison.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | Hits | Faster |
|---|---:|---:|---:|---:|---:|---|
| match-all | 5.96 | 5.32 | 1,022 | 1,224 | 247,249,096 | floor |
| term `GET / HTTP/1.0` | 7.13 | 5.57 | 970 | 1,154 | 1,890,606 | floor |
| timestamp ≥ 1998-05-15 | 947.9 | 6.09 | 7.82 | 1,151 | 226,905,512 | Solr |
| 1998-05-01 AND status 200 | 44.9 | 33.2 | 170 | 231 | 991,488 | Solr |
| 1998-05-01 AND status 400 | 6.70 | 6.13 | 1,030 | 1,143 | 20 | floor |
| `@timestamp` desc | 10.7 | 5.56 | 660 | 1,246 | 247,249,096 | floor |
| `@timestamp` asc | 58.2 | 5.54 | 132 | 1,258 | 247,249,096 | Solr |
| `size` desc | 7.17 | 6.14 | 986 | 1,186 | 247,249,096 | floor |
| `size` asc | 6.47 | 5.75 | 1,095 | 1,211 | 247,249,096 | floor |
| `status` desc | 6.66 | 6.22 | 1,063 | 1,146 | 247,249,096 | floor |
| `status` asc | 6.46 | 5.50 | 1,098 | 1,264 | 247,249,096 | floor |

### PMC

Unmerged. Elasticsearch 54 segments, Solr 12. Races `f1f7fb4e` and `173b4911`. Hits match. All three searches are on the adapter floor.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | Hits |
|---|---:|---:|---:|---:|---:|
| match-all | 7.47 | 5.37 | 746 | 1,191 | 574,199 |
| term `body:physician` | 7.66 | 5.61 | 898 | 1,085 | 41,344 |
| phrase `body:"newspaper coverage"` | 8.45 | 5.84 | 845 | 1,200 | 141 |

### StackOverflow

Unmerged. Elasticsearch 62 segments, Solr 27. Races `bafdc5a8` and `f1d25d5c`. Hits match on all five. The date sort is on the adapter floor. `type:question` has a 5.6 ms median, but Solr's mean throughput on that operation is 102 ops/s against 1,008.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | Hits | Faster |
|---|---:|---:|---:|---:|---:|---|
| match-all | 6.03 | 5.72 | 919 | 1,122 | 36,062,278 | floor |
| term `type:question` | 6.67 | 5.64 | 1,008 | 102 | 14,015,379 | see note |
| term `tags:java` | 6.79 | 5.56 | 1,032 | 1,251 | 1,269,994 | floor |
| phrase `body:"null pointer"` | 46.9 | 36.1 | 158 | 218 | 30,584 | Solr |
| `creationDate` desc | 81.4 | 5.60 | 87.5 | 1,235 | 36,062,278 | Solr |

## What this does not claim

- OpenSearch, plain Solr, and `nyc_taxis` were not in this comparison. Elasticsearch was not re-run on 7 Dec.
- Indexes were not force-merged. Search times belong to the segment counts in the size table.
- NOAA queries are numeric range intersections, not the text path.
- On HTTP logs, `request.raw` is a keyword with `ignore_above: 256` on Elasticsearch and a string field on Solr, because values can exceed 255 bytes.
- A median on the adapter floor does not show which engine is faster. The StackOverflow `type:question` row is the case where the median matches and the throughput does not.

# Appendix: earlier measurements

Everything in this appendix is an earlier run. Do not cite it against the tables at the top. The appendix is kept so the older race ids stay with the writeups that produced them.

# Geonames full-corpus comparison

All 11,396,503 documents from `documents-2.json.bz2`, one engine at a time, both
through the adapter on `127.0.0.1:19200`, heap 8g, 8 clients, bulk size 5000,
force-merge to 1 segment, no target throughput. Not `--test-mode`.

Machine: 12 cores, 31 GiB RAM, NVMe, Linux 6.8. The ES arm ran second-pass with
the corpus in page cache; the Solr arm ran with Solr translating every bulk.

OpenSearch was not run.

## Setup

| | Elasticsearch | Solr+Luxir |
|---|---|---|
| Race | `7b7ab844-dc53-4d73-9aa1-396c61be9426` (629 s) | `2854fd42-6053-4d5d-87a0-659e3c3dbe8b` (1203 s) |
| Real version | 9.5.6 (released tarball), Lucene 10.5.2, JDK 27 | 11.0.0-SNAPSHOT `d2d7cf1edd`, Lucene 10.4.0, JDK 22, `libluxir_lucene.so` |
| Index | 11,396,503 docs, 1 shard, 1 segment, 2.6 GB | 11,396,503 docs, 1 Luxir segment (`_c_Luxir_0.*` + Lucene104 sidecars), 5.0 GB |
| Error rate | 0 on every operation | 0 on every operation |

Rally reports 7.17.0 for both because the adapter spoofs `GET /`. Versions above
are from the engines' own APIs.

Force-merge runs in `polling` mode (track change): Rally's 10 s client timeout
is caught and the merge is tracked through `GET /_tasks` until done. The
adapter runs the Solr optimize in a background thread (1800 s cap) and answers
`/_tasks` for it.

## Indexing

| | Elasticsearch | Solr+Luxir |
|---|---:|---:|
| Wall-clock | ~121 s (~94,453 docs/s mean) | ~587 s (~19,426 docs/s mean) |
| Bulk p50 | 334 ms | 1,916 ms |
| Bulk p90 | 448 ms | 2,448 ms |
| Bulk p100 | 10.8 s | 32.5 s |

The Solr number is not the engine's indexing speed. Every bulk is rewritten in
the Python adapter (id, lat/lon, `.raw` to `_raw`); ES bulks are proxied
unchanged. The published direct Solr+Luxir figure on similar hardware is about
120k docs/s. The ES figure also benefits from a warm page cache on this
second race of the day (the aborted first race indexed at ~42k docs/s mean).

## Search

p50 latency and mean throughput over 30 s, 8 clients.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s |
|---|---:|---:|---:|---:|
| match-all | 46.0 | 44.9 | 167 | 174 |
| term `country_code.raw:AT` | 46.1 | 45.0 | 167 | 174 |
| phrase `name:"Sankt Georgen"` | 46.7 | 45.0 | 166 | 173 |
| population desc | 52.4 | 155.4 | 145 | 50 |
| population asc | 46.0 | 152.4 | 168 | 50 |
| geonameid desc | 62.6 | 153.3 | 127 | 51 |
| geonameid asc | 51.9 | 151.2 | 151 | 51 |

Eight clients through the adapter floor at about 45 ms land near 170 ops/s
(`8 / 0.045`). Match-all, term and phrase sit on that floor for both engines.

Sorts separate the engines. Both engines used their fast path: Elasticsearch
sorted on Lucene 10.5 doc values; the Luxir core reported
`luxirCodec.path: native` for population desc (QTime 129 ms single client),
geonameid desc (93 ms) and the phrase (23 ms). The term was native too
(28 ms). Match-all reports `luxirCodec: None` (score sort path), as at 1k.
Elasticsearch sorts are 2.5-3x faster than Luxir native sorts on this machine
at 8-client concurrency through the same adapter hop.

## Hit counts (untimed, after each race)

Identical on both engines:

| Query | Hits |
|---|---:|
| match-all | 11,396,503 (`eq`, `numFoundExact`) |
| term `country_code.raw:AT` | 46,502 |
| phrase `name:"Sankt Georgen"` | 58 |
| term `country_code.raw:US` (not in the race) | 2,230,369 |

The raced term and phrase are non-empty on the full corpus (they were 0 on the
1% slice). Top population hit: Earth, 6,814,400,000 (ES id `In7Yz6EB-FvD4G0A2KkJ`).

## Post-race verification (Nov 13): what the race could and could not see

Measurements taken after the races, single client, direct to each engine,
same machine, no adapter. 15 samples, median.

| Operation | ES direct | Solr+Luxir direct |
|---|---:|---:|
| match-all | 9.1 ms | 1.6 ms |
| term `AT` | 13.3 ms | 1.6 ms |
| phrase | 13.4 ms | 1.8 ms |
| population desc | 26.9 ms | 97.8 ms |
| geonameid desc | 27.0 ms | 94.8 ms |

8-client direct sort throughput (15 s): population desc ES 816 ops/s vs Solr 64;
geonameid desc ES 686 vs Solr 65.

Two shim artifacts distorted the race numbers:

1. **The ~45 ms floor was TCP delayed-ACK, not engine time.** Python's
   http.server did not set TCP_NODELAY; every keep-alive response stalled
   ~40 ms. Fixed with `disable_nagle_algorithm = True` on the adapter
   (verified: keep-alive match-all 43.5 ms -> 1.9 ms through the shim).
   Both arms paid it equally, but it hid the direct-query differences above.
2. **Solr's 19k docs/s indexing was the adapter's GIL, not Solr.** One
   5000-doc translation costs 130 ms of Python; 8 concurrent translations
   serialize on the GIL at an aggregate 19,737 docs/s, which matches the
   race's 19,426. Direct, Solr+Luxir ingested the same batch in 191 ms
   (~26k docs/s single client; the published direct figure is ~120k docs/s
   with 12 threads).

What survives from the race: the sort comparison. Even measured directly,
Elasticsearch sorts are 3.5-3.6x faster single client and 10-12x higher
throughput at 8 clients on this machine. The Luxir core reported
`luxirCodec.path: native` on the sorts; the loss is the native path's, not a
fallback. For context, the published Luxir sort win (56 ms, 2.5-3x) is
against stock Solr, not against Elasticsearch.

What the race hid: on match-all, term and phrase, direct Luxir is 5-8x faster
than Elasticsearch (1.6-1.8 ms vs 9.1-13.4 ms).

## Re-race with the fixed adapter (Nov 13, canonical numbers)

Both adapter fixes in place (TCP_NODELAY; polling force-merge). Same corpus,
same 8 clients, same adapter hop for both engines. These replace the search
numbers above as the record.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s |
|---|---:|---:|---:|---:|
| match-all | 5.38 | 5.71 | 1,209 | 1,140 |
| term `country_code.raw:AT` | 5.55 | 5.80 | 1,279 | 1,193 |
| phrase | 5.47 | 5.84 | 1,284 | 1,196 |
| population desc | 8.66 | 122.75 | 800 | 64 |
| population asc | 5.60 | 121.43 | 1,281 | 65 |
| geonameid desc | 8.13 | 123.78 | 881 | 64 |
| geonameid asc | 9.57 | 122.53 | 761 | 65 |

Indexing: ES 83,220 docs/s (race `ac423738`, 651 s, one 2.6 GB segment);
Solr 19,139 docs/s (race `ac577379`, 1,189 s, one Luxir segment, 5.0 GB) —
the Solr figure is the adapter's GIL translation ceiling (~19.7k docs/s
measured in isolation), not the engine.

Reading:

- Cheap queries (match-all, term, phrase) are a statistical tie at ~5.5 ms
  and ~1,200 ops/s. That is the 8-client concurrency ceiling of the Python
  adapter path, not the engines: direct single-client, Luxir serves these in
  1.6-1.8 ms against ES's 9.1-13.4 ms (see the direct table above). The race
  cannot show that gap at this concurrency through this shim.
- Sorts are the one clean in-race separation and they go to Elasticsearch:
  8-10 ms and 800-880 ops/s against 122-124 ms and ~64 ops/s. This survives
  direct measurement with no shim (ES 27 ms vs Luxir 98 ms single client; 816
  vs 64 ops/s at 8 clients). The Luxir sorts ran the native path.
- Indexing throughput through the shim is only meaningful for the proxied ES
  arm. For Solr+Luxir it measures the shim.

### Direct indexing comparison (Nov 13)

The race cannot rank the engines' indexing: the Solr arm's number is the
adapter's GIL ceiling. This is the direct measurement — same 1,000,000-doc
prefix of the corpus, 8 client threads, batches of 5000, pre-encoded payloads
so only the engine is timed, heap 8g, one engine running at a time:

| | Elasticsearch 9.5.6 | Solr+Luxir 11.0.0 |
|---|---:|---:|
| 1M docs, 8 clients | 12.0 s = **83,257 docs/s** | 9.8 s = **101,882 docs/s** |

Solr+Luxir indexes 1.22x faster than Elasticsearch on this machine, direct.
This matches the shape of the published direct figures (Luxir ~120k vs stock
Solr ~80k docs/s on 12 threads). The race's ES figure (83,220 docs/s) equals
this direct figure, confirming the proxied race path costs ES nothing; the
race's Solr figure (19,139 docs/s) is the shim, not the engine.

## Why the Solr+Luxir index is 5.0 GB against Elasticsearch's 2.6 GB

Per-file breakdown of each engine's single merged segment (same 11,396,503
documents, same fields, same machine):

| Component | ES | Solr+Luxir |
|---|---:|---:|
| Stored fields | 1.03 GB (`.fdt`) | 1.05 GB (`.lxs`) |
| Doc values / columns | 0.60 GB (`.dvd`) | 0.79 GB (`.lxv`) |
| Inverted index, text+keyword fields | 0.86 GB (Lucene104 `.tim/.doc/.pos`) | **2.73 GB** (`.lxd` + Luxir `.tim/.tip`) |
| Unique-key (`id`) postings | 0.09 GB (compact id format + bloom) | **0.62 GB** (Lucene104 `.tim/.doc` for the id) |
| Geo points | 0.21 GB (`.kdd`) | 0.05 GB (`.lxp`) |
| Norms | 0.07 GB | 0.08 GB |
| **Total** | **~2.86 GB** | **~5.32 GB** |

Two components explain nearly the whole 2.5 GB difference:

1. **Luxir's native inverted index (`.lxd`) is ~3x larger than Lucene's
   postings for the same fields.** The Luxir format is 8-byte aligned and read
   in place (zero-copy, no per-block deserialization) instead of Lucene's
   bit-packed, block-compressed postings. That alignment/compactness trade is
   the design choice that produces the 1.6-1.8 ms native queries; the cost is
   about +1.9 GB here. The published stock-Solr comparison shows the same
   trade: stock Solr (all-Lucene) 3.6 GB vs Luxir 5.0 GB.
2. **The `id` field costs 0.62 GB on Solr vs 0.09 GB on ES.** Luxir keeps the
   unique key on Lucene104 postings (Lucene applies deletes through its own
   postings), and 11.4M unique geonameid strings cost 499 MB of terms
   dictionary alone. Elasticsearch stores its auto-generated ids in a
   dedicated compact format plus a 14 MB bloom filter.

Everything else is close: stored fields are equal (ES's compressed `_source`
1.03 GB vs Luxir's stored fields 1.05 GB), doc values differ by 0.19 GB (same
alignment trade, smaller effect), and Luxir's geo points are actually 4x
smaller than ES's `.kdd`.

### High-client indexing and improvement levers (Nov 16)

Direct 1M-doc tests at more client counts (single runs, JDK 22 / 8g heap):

| Clients | Solr+Luxir | Elasticsearch |
|---|---:|---:|
| 8 | 101,882 docs/s | 83,257 docs/s |
| 12 | 89,792 docs/s | 85,538 docs/s |
| 16 | 131,706 docs/s | 104,796 docs/s |

Both engines scale past 8 clients; single-run variance at 12-16 clients is
large (Solr's 8/12/16 spread is 90k-132k without a clean trend), so repeated
runs are needed before ranking client counts. JDK 25 was tried (16 clients,
93,766 docs/s, queries unchanged): no measurable gain over JDK 22.

Where Luxir's index bytes go (measured, file by file): the `.lxd` postings and
`.lxv` columns are uncompressed and 8-byte aligned by design (only `.lxs`
stored fields are LZ4-compressed) — that in-place, zero-copy layout is what
produces the 1.6-1.8 ms native queries. The unique key stays on Lucene104
postings (617 MB here, because Lucene applies deletes through its own
postings), and fields with terms over 255 bytes (`alternatenames_raw`) also
stay on stock Lucene formats.

### Three-way index size comparison (Nov 16)

Stock Solr (all-Lucene codecs, `gn_stock` configset) indexed with the same
corpus on this machine, force-merged to one segment: 3.69 GB, matching the
published 3.6 GB. Decimal GB; each engine holds the same 11,396,503 documents
in one segment.

| Component | Stock Solr (Lucene 10.4) | Solr+Luxir | Elasticsearch (Lucene 10.5) |
|---|---:|---:|---:|
| Stored fields | 0.94 | 1.05 | 1.03 |
| Doc values / columns | 0.49 | 0.79 | 0.60 |
| Inverted index | 2.15 (all fields) | **3.35** (2.73 native `.lxd` + 0.62 Lucene104) | 0.95 (0.86 + 0.09 id format) |
| Geo points | 0.04 | 0.05 | 0.21 |
| Norms | 0.08 | 0.08 | 0.07 |
| **Total** | **3.69** | **5.32** | **2.86** |

Luxir is 1.44x stock Solr and 1.86x Elasticsearch; ES is 0.77x stock.

Correction to the earlier note: the Luxir index's Lucene104 fallback files
(0.62 GB) hold the `id` AND `alternatenames_raw` (terms over 255 bytes) —
the `.lxm` metadata lists every other field as native, including the
`alternatenames` text field.

Elasticsearch per-field (`_disk_usage`, top fields, MB):

| field | total | inverted | stored | doc values |
|---|---:|---:|---:|---:|
| _source | 948 | — | 948 | — |
| alternatenames.raw | 240 | 122 | — | 118 |
| location | 196 | — | — | 91 (+points) |
| name.raw | 194 | 109 | — | 85 |
| asciiname.raw | 188 | 105 | — | 83 |
| _id | 167 | 85 | 81 | — |
| alternatenames (text) | 145 | 138 | — | — |
| name (text) | 110 | 98 | — | — |
| asciiname (text) | 105 | 93 | — | — |
| geonameid | 79 | — | — | 34 |
| _seq_no (ES-internal) | 74 | — | — | 29 |

ES all-fields totals: inverted 0.94, stored 1.03, doc values 0.60, points
0.21, norms 0.07 GB.

### Config-level size dial, measured (Nov 17)

Full corpus re-indexed with 12 `*_raw` string fields and `_version_` set to
`indexed="false"` (docValues kept, so facets/sorts stay native; term queries on
those fields stop working). One segment:

| | Full schema | Slim schema |
|---|---:|---:|
| `.lxd` native postings | 2.62 GB | **2.24 GB** |
| `.lxs` stored fields | 1.05 GB | 1.03 GB |
| `.lxv` columns | 0.79 GB | 0.74 GB |
| Lucene104 fallback (`id` + `alternatenames_raw`) | 0.62 GB | 0.61 GB |
| **Total** | **5.32 GB** | **4.91 GB** |

The whole dial saves 410 MB (7.7%). The format cost is intrinsic to the native
text postings (alignment, framing, per-block impact floats, trie terms), not
to schema fat. The codec-level levers remain the real path: native docs-only /
norms-free text fields (today `nativeCandidate` requires positions+norms
exactly, so `omitPositions`/`omitNorms` push a field onto the Lucene fallback),
the DocStream TODOs, impact compaction, trie-vs-FST dictionary size, the
255-byte term limit (`alternatenames_raw`), and a native delete path for the
unique key.

## Notes

- Solr bulk and sort numbers include the adapter; the adapter is a single
  Python process on the same machine as Rally and the engine.
- ES data dir kept (distros/elasticsearch-9.5.6/data), 2.6 GB; Solr core kept
  (bench-work/solr-home/geonames), 5.0 GB.
- Force-merge needed the polling fix: Rally's ES client times out any request
  at 10 s and the default force-merge runner aborts on that timeout. Race
  history: first ES full race (`5246dcea`) aborted at force-merge after
  indexing; the fix is the `polling` mode plus the adapter's background
  optimize and `/_tasks` fake.

# HTTP logs full-corpus comparison

247,249,096 documents, the seven official Rally files summed
(2,708,746 + 9,697,882 + 13,053,463 + 17,647,279 + 10,716,760 + 11,961,342 +
181,463,624). One index `logs`, 1 shard, 0 replicas, refresh -1, bulk 5,000,
8 clients, no throughput cap. Heap 8 GB. Not `--test-mode`.

Searches: match-all, term `request.raw = "GET / HTTP/1.0"`, a wide
`@timestamp` range (1998-05-15 through 2027-01-01), a separate one-day window
(1998-05-01 through 1998-05-02) AND status 200, that same day AND status 400,
and match-all sorted on `@timestamp`, `size`, and `status` in both directions.
Aggregations, scroll, and the official throughput cap are not in this track.

## What was checked

Indexing times are the last of the 8 Rally workers, from `~/.rally/logs/rally.log`.
Elasticsearch search latency and throughput are Rally's `race.json` for the
completed race. The wide range and the two status-in-range queries on
Elasticsearch are the later `ranges-only` race; the first pass sent epoch
seconds with no `format`, and Elasticsearch read them as milliseconds. Those
first-pass latencies (about 5 ms) are discarded.

Solr's full race died on the first search after a force-merge that returned in
46 seconds and left the index at 25 segments, so that race wrote no
`results`. Indexing time is from the driver log of that failed race. Search
numbers are the later `queries-only` race against that same index. Solr hit
counts are from `solr.log` during that race (`hits=` on `/select`), not from
Rally.

## Setup

| | Elasticsearch | Solr+Luxir |
|---|---|---|
| Indexing race | `a142afa8-15fe-43a1-880e-5fb0b9f67e41` | `16b35eb4-336c-4d78-a087-a6f5468cd189` (failed at the first search) |
| Search race | same, plus ranges `99211104-93da-4d2d-a29e-9db90db6b60e` | `fcc99e39-3a98-4fea-a438-dfa37c63f000` |
| Documents | full corpus, bulk error rate 0 | 247,249,096, confirmed by match-all `hits` |
| Segments at search time | 1 (node `segment_count` was 4: this index plus geonames, geopoint, and NOAA, each already 1 segment) | 25 (`.si` files still on disk) |
| Force-merge | 5,538 s, to 1 segment | 46 s, segment count unchanged |
| Error rate on the measured searches | 0 | 0 |

## Indexing

Wall-clock rate is 247,249,096 divided by the time until the last client finished.

| | Elasticsearch | Solr+Luxir |
|---|---:|---:|
| Last client finished | 1,986 s | 14,228 s |
| Wall-clock rate | 124,500 docs/s | 17,377 docs/s |
| Rally mean throughput | 129,703 docs/s | not recorded (race failed before the report) |
| Bulk p50 / p99 / p100 | 191 ms / 2.59 s / 11.8 s | not recorded |

Elasticsearch finished 7.16× sooner (3.4 hours less). Rally's mean throughput
is higher than the wall-clock rate, as on the 1% geonames run; the wall-clock
row is the comparison. The Solr figure includes adapter translation. There is
no direct-ingest measurement for this corpus.

## Index size

| | Bytes | Per document |
|---|---:|---:|
| Elasticsearch `logs` | 20,541,595,671 (19.13 GiB) | 83.1 |
| Solr+Luxir `logs` | 21,281,075,743 (19.82 GiB) | 86.1 |

Solr is the size of `bench-work/solr-home/logs` (25 segments). Elasticsearch is
inferred: Rally's node `store_size` at the end of the race was 33,580,384,428
(`_all.total.store.size_in_bytes`), and the three indexes still on that node
measure 13,038,788,757 today (geonames 2.86 GB, geopoint 3.51 GB, NOAA 6.67 GB).
The difference is the deleted `logs` index. Solr is 3.6% larger.

## Search

p50 latency and mean throughput, 8 clients, 10 s warmup, 30 s measure.
Elasticsearch ranges are the corrected remeasure.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | Solr hits |
|---|---:|---:|---:|---:|---:|
| match-all | 5.41 | 5.64 | 1,177 | 1,132 | 247,249,096 |
| term `GET / HTTP/1.0` | 5.67 | 43.2 | 1,230 | 184 | 1,890,606 |
| timestamp ≥ 1998-05-15 | 16,787 | 40.9 | 0.11 | 193 | 226,905,512 |
| 1998-05-01 day AND status 200 | 76.6 | 48.5 | 98.7 | 161 | 991,488 |
| 1998-05-01 day AND status 400 | 6.35 | 6.47 | 1,113 | 1,089 | 20 |
| `@timestamp` desc | 12.0 | 2,489 | 582 | 2.93 | 247,249,096 |
| `@timestamp` asc | 444 | 2,727 | 17.8 | 2.83 | 247,249,096 |
| `size` desc | 1,115 | 2,585 | 6.46 | 2.80 | 247,249,096 |
| `size` asc | 5.66 | 2,413 | 1,251 | 3.00 | 247,249,096 |
| `status` desc | 43.7 | 2,422 | 174 | 2.96 | 247,249,096 |
| `status` asc | 5.59 | 2,383 | 1,277 | 3.01 | 247,249,096 |

Solr server QTime on the wide range was 18–43 ms while Rally measured 41 ms,
so the adapter is not inventing that result. The range query in the Solr log
is `timestamp:[1998-05-15T00:00:00Z TO 2027-01-01T00:00:00Z}`.

## How to read this later

- Match-all, the 20-hit status-400 query, and the Elasticsearch term, `size`
  asc, and `status` asc all sit on the adapter floor of about 5.5 ms. Those
  are not engine latencies. The Elasticsearch term advantage over Solr's 43 ms
  is at least 7.6×; the engine may be faster than the floor shows.
- The wide range is a real query: 226,905,512 hits, 91.8% of the corpus.
  Elasticsearch completed about 3 requests in the 30 s window, all near 17 s.
  The direction is solid and the sample is thin. Elasticsearch hit counts for
  this corpus were not stored, and the index has been deleted, so equality of
  hit counts is unchecked.
- `request.raw` is a keyword with `ignore_above: 256` on Elasticsearch. On
  Solr it is `string_long` (`solr.StrField`), not a Luxir string, because the
  value can exceed 255 bytes.
- Sorts ran on 1 Elasticsearch segment and 25 Solr segments. A one-segment
  Solr index was not measured: the optimize did not fit in the 8 GB heap.
- `size` asc and `status` asc are at the Elasticsearch floor while the
  descending sorts are not. That split is in the race file; the top document
  ids were not recorded.

# Geopoint full-corpus comparison

Superseded by the 2 Dec tables at the top.

60,844,404 PlanetOSM points. One index `osmgeopoints`, 1 shard, 0 replicas,
bulk through the adapter, 8 clients. **Indexing numbers (1 Dec 2026, not the table at the top):**
`location` is `solr.LatLonPointSpatialField` under the Luxir codec (2-D points
stay on Lucene BKD via LuxirPointsFormat's delegate). Index-only; **not**
force-merged. Queries were not rerun. Lab detail:
`bench-work/rerun-logs/results.md`.

| | Elasticsearch 9.5.6 | Solr+Luxir LatLon |
|---|---|---|
| Race | index `832b97e0` | index `db3531a0` |
| Indexing duration | 220.490 s wall (worker 4), Rally mean 280,016 docs/s | 154.530 s wall (worker 7), Rally mean 433,191 docs/s |
| Wall-clock rate | 275,951 docs/s | 393,738 docs/s |
| Wall-time ratio | 1× | **0.70×** (adapter path) |
| Error rate | 0 | 0 |
| Documents | 60,844,404 | 60,844,404 |
| Refresh | 2.866 s | 26.237 s |
| Segments | 36 | 9 |
| Index bytes | 4,654,644,437 (race snapshot, ~76.5 B/doc) | 2,486,263,697 (~40.9 B/doc) |
| Search errors | 0 on the earlier query race `e74e16db` | 0 on the earlier query race `5849d405` |

Solr worker times were 126.5, 126.6, 127.0, 128.1, 128.9, 153.1, 153.6, 154.5 s.
Earlier the same session, with geopoint translation still in the adapter
process, race `08ecd80a` was 420.971 s wall, 144,533 docs/s, 2,416,198,896
bytes, 8 segments. Eight threads translating together were limited by the GIL
to about 148k docs/s, which matched that wall. A direct post of already-built
JSON (24,000,000 docs, 8 clients, same configset, still inside the RAM buffer)
reached 677,174 docs/s, so the engine was not the limit. Building the Solr JSON
in a 4-process pool and posting outside that pool is race `db3531a0`.

The previous published pair was Elasticsearch `8b7e614f` at 367 s / 165,789 docs/s
and Solr `5ae1c3f9` at 424 s / 143,648 docs/s (1.15×). The search table is still
the earlier LatLon races (`b94114a8` / `5849d405` and `e74e16db`). The indexes
from this pair were deleted after timing. The searched Solr index is still
`b94114a8` (3,428,615,865 bytes, 12 segments).
A direct LatLon ingest proof (no Rally adapter) was not re-timed; it had
reached ~96k docs/s before commit and ~81k with commit.

Search, p50 and mean throughput, 8 clients, 30 s:

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | ES hits | Solr hits |
|---|---:|---:|---:|---:|---:|---:|
| bbox | 186.3 | 214.6 | 37.0 | 34.9 | 12,416,674 | 12,416,671 |
| distance 400 km | 75.2 | 92.6 | 94.7 | 82.3 | 3,095,669 | 3,095,668 |
| polygon | 123.4 | 221.0 | 59.3 | 35.4 | 11,541,602 | 11,541,601 |
| distance sort | 6,435 | 2,909 | 1.07 | 2.38 | 60,844,404 | 60,844,404 |

Hits match within 1–3 documents (no RPT over-cover). Distance-sort now
produces Solr latency samples.

### Superseded: RPT geopoint (pre-LatLon)

Older races used `SpatialRecursivePrefixTreeFieldType` and force-merge to 1
segment: ES `d976de3d` (229 s, 266k docs/s, 3,507,917,901 bytes) and Solr
`69ad78d5` (1,994 s, 30,509 docs/s, 4,907,587,951 bytes). Solr hits were
2.1–2.9% high (`distErrPct` 0.025); distance-sort had no Solr sample. Do not
use those rows for the published LatLon comparison.

# NOAA full-corpus comparison

33,659,481 documents, index `weather-data-2016`. Eight `TRANGE` intersections
from the default challenge. Aggregations were not run. Both races succeeded.

| | Elasticsearch | Solr+Luxir |
|---|---|---|
| Race | `a6022a01-f9bd-4813-9ff2-9f34c8d1f8f5` | `a564e94b-848f-4598-8fc7-2871e93c98e4` |
| Indexing duration | 288 s, Rally mean 125,348 docs/s | 2,625 s, Rally mean 12,788 docs/s |
| Wall-clock rate | 117,100 docs/s | 12,822 docs/s |
| Bulk p50 | 239 ms | 3,064 ms |
| Segments | 1 | 1 |
| Index bytes | 6,674,793,987 (6.22 GiB) | 6,317,208,161 (5.88 GiB) |
| Search errors | 0 | 0 |

Solr is 5.4% smaller on this corpus.

Search, p50 and mean throughput. Hit counts were re-read on 24 Nov 2026.
Solr matches Elasticsearch on every query.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | Hits |
|---|---:|---:|---:|---:|---:|
| TRANGE 0..30 | 253.7 | 479.8 | 29.0 | 15.2 | 11,657,335 |
| TRANGE -20..-10 | 44.7 | 326.4 | 173 | 24.2 | 1,097,836 |
| 0..30 AND JA | 27.9 | 519.2 | 269 | 15.0 | 75,662 |
| -20..-10 AND JA | 40.4 | 303.8 | 190 | 25.7 | 859 |
| -20..-10 AND US | 60.3 | 287.1 | 127 | 26.3 | 724,681 |
| 0..30 AND US | 379.3 | 970.8 | 20.1 | 7.7 | 7,985,222 |
| -20..-10 OR JA | 62.5 | 293.6 | 118 | 27.1 | 1,259,847 |
| 0..30 OR JA | 347.3 | 471.2 | 22.5 | 16.2 | 11,744,543 |

Elasticsearch was faster on all eight. The Solr queries are two Luxir double
points intersected, then optionally a keyword. The wide range is 34.6% of the
corpus.

# PMC full-corpus comparison

574,199 full-text papers. One index `pmc`, 1 shard, 0 replicas, bulk size 500,
8 clients. Force-merge was not run on either engine: it needs a second copy of
the index, and that copy does not fit above the 15 GB free-disk floor. Both
search measurements are on the unmerged index.

Empty `pmid` strings were omitted on the Solr arm. The int point type rejects
`""`. Elasticsearch indexed the same 574,199 documents. The three body queries
below match on hits.

## Setup

| | Elasticsearch | Solr+Luxir |
|---|---|---|
| Indexing race | `b1583511-85bc-4b25-9bd8-ab25433919eb` (stopped during force-merge; no `results`) | `69413df5-12b5-40e1-9545-04df7701c7e7` |
| Search race | `f02fa84a-8cc3-412f-88c5-f91a928595e5` | `5d019d63-fd16-4e8b-8e64-b47d1eeaee9b` |
| Documents | 574,199 | 574,199 |
| Last client finished | 993 s | 363 s |
| Wall-clock rate | 578 docs/s | 1,581 docs/s |
| Rally mean throughput | not recorded | 1,876 docs/s |
| Bulk p50 | not recorded | 1,475 ms |
| Segments | 27 | 17 |
| Index bytes | 28,093,897,782 (26.2 GiB, 48,927 B/doc) | 30,160,953,744 (28.1 GiB, 52,527 B/doc) |
| Search errors | 0 | 0 |

Elasticsearch indexing time is the last of 8 workers in the aborted race.
Solr indexing time is the last worker in `~/.rally/logs/rally.log`. Solr is
7.4% larger. Hit counts were read from each live index before it was deleted.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | Hits |
|---|---:|---:|---:|---:|---:|
| match-all | 7.35 | 5.85 | 791 | 1,113 | 574,199 |
| term `body:physician` | 7.40 | 6.28 | 918 | 1,104 | 41,344 |
| phrase `body:"newspaper coverage"` | 8.23 | 6.90 | 867 | 1,043 | 141 |

The three searches sit on the adapter floor. A single Solr request reported
QTime 0 ms, 1 ms, and 2 ms.

# StackOverflow full-corpus comparison

36,062,278 questions and answers from the official Rally `so` corpus
(`posts.json.bz2`). One index `so`, 1 shard, 0 replicas, bulk size 5,000,
8 clients. The official transforms and frequent-item aggregations were not
run. Force-merge was not run on either engine. Elasticsearch was indexed
while the 34 GB JSON was still on disk, and a second copy of its 48 GB index
would have dropped free disk under 15 GB. Solr was left at 19 segments so the
search comparison stays on unmerged indexes.

## Setup

| | Elasticsearch | Solr+Luxir |
|---|---|---|
| Indexing race | `6d66559f-5a6a-4176-9862-337a9d2686a4` | `95484af3-6c0b-4a4e-b4c6-192ae764699b` |
| Search race | `b4c6a326-ff7c-4f91-a745-5293ab51ad8a` | `f118c462-e426-41d4-8b28-b3cc035aeaae` |
| Documents | 36,062,278 | 36,062,278 |
| Last client finished | 1,924 s | 2,041 s |
| Wall-clock rate | 18,740 docs/s | 17,677 docs/s |
| Rally mean throughput | 23,979 docs/s | 17,619 docs/s |
| Bulk p50 | 1,222 ms | 2,085 ms |
| Segments | 58 | 19 |
| Index bytes | 51,826,465,410 (48.3 GiB, 1,437 B/doc) | 38,621,532,339 (36.0 GiB, 1,071 B/doc) |
| Search errors | 0 | 0 |

Indexing time is the last of 8 workers. Solr is 25% smaller. Hit counts were
read from each live index and match on every query. `creationDate` values
had no timezone; the adapter appends `Z` for Solr.

| Operation | ES p50 (ms) | Solr p50 (ms) | ES ops/s | Solr ops/s | Hits |
|---|---:|---:|---:|---:|---:|
| match-all | 5.84 | 5.91 | 1,051 | 1,106 | 36,062,278 |
| term `type:question` | 6.43 | 6.17 | 1,084 | 1,119 | 14,015,379 |
| term `tags:java` | 6.66 | 5.94 | 1,073 | 1,180 | 1,269,994 |
| phrase `body:"null pointer"` | 41.8 | 58.0 | 179 | 134 | 30,584 |
| `creationDate` desc | 86.4 | 488.9 | 86.5 | 15.5 | 36,062,278 |

Match-all and both terms sit on the adapter floor. Elasticsearch is faster
on the phrase and on the date sort. A single Solr request reported QTime
0 ms, 0 ms, 0 ms, 56 ms, and 400 ms for those five.
