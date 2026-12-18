# Running Luxir inside Solr

Links written as `results/...` point at the local rally-comparison workspace. Those result files are not in this repository.

Apache Solr has always kept its index in Apache Lucene. Lucene analyzes the text, writes the segments, and executes the queries. Solr is the server in front of that library: the HTTP API, the schema, and the collection an application talks to. Every stock Solr result below is that pairing, official Solr with Lucene’s codec.

[Luxir](https://luxir.org/) is a separate search engine, written in C++ by Yonik Seeley, the original author of Solr. It is built to do more search per core and per gigabyte. A work-stealing scheduler spreads indexing, merging, and query execution across cores. There is no garbage collector and no JVM heap ceiling; segments are immutable and memory-mapped. Postings decoding, scoring, and vector distance use SIMD, and top-k queries prune with block-max bounds when the request allows it. Full-text ranking, facets, vectors, and analytics share one index.

The published comparison of that engine with Lucene is [SearchBench](https://yonik.com/bench/). Elasticsearch and OpenSearch are the reference engines because both are built on Lucene. On the [full-text suite](https://yonik.com/bench/full-text/), a 10 million document Wikipedia index, Luxir’s geometric-mean throughput was 1.6× Elasticsearch and 2.0× OpenSearch at one connection. The per-query spread runs from ties on two frequent-term counts to about 10×. On the [indexing suite](https://yonik.com/bench/indexing/), bringing those 10 million documents to one searchable segment took Luxir 19.3–19.6 seconds. Elasticsearch took 177–190 seconds and OpenSearch 194–196, about 9–10× as long, and most of that gap was Lucene’s single-threaded force-merge. The harness, configurations, and raw results are public. Those runs are standalone Luxir. Solr is left out of SearchBench on purpose.

This article asks a different question: what changes when Luxir runs inside Solr, next to stock Solr+Lucene and Elasticsearch, on the same Rally workloads.

## Rally, and the adapter that drives Solr

Every benchmark here uses [Rally](https://github.com/elastic/rally), the tool the Elasticsearch project uses for its own benchmarks, and the public datasets that come with it. Rally 2.13.0 drives seven full corpora: Geonames, PMC, NOAA, Geopoint, StackOverflow, HTTP logs, and NYC taxis. The same tracks, the same eight clients, and the same operations run against three configurations:

- Elasticsearch, which Rally already speaks
- Solr+Lucene, official Solr with the standard Lucene codec
- Solr+Luxir, the same Solr API with supported fields and operations handed to Luxir

Rally’s client speaks the Elasticsearch HTTP API. The adapter is what makes the Solr runs possible. Rally connects to it as if it were an Elasticsearch node. On an Elasticsearch run it forwards the request. On a Solr run it rewrites each bulk, and the query and sort bodies these tracks use, into Solr JSON and posts that to one core. A Solr append time therefore includes that translation. The translation is measured on its own below, and it stays inside the published Solr rate.

The same adapter is a way for an Elasticsearch client to use Solr underneath. In this work it only serves Rally. The plan is to publish it as its own repository. What it translates today is the bulk indexing and the query and sort forms in these seven tracks.

Inside Solr, the integration uses Java’s Foreign Function and Memory API. Solr still owns the HTTP API, and Lucene still manages the index lifecycle. A Luxir text field can hand tokenization and indexing to a native inverter. Supported queries and sorts run in native code; other operations fall back to Lucene. The tested configuration also changes field types, analysis, and the JSON update handler, so a result here belongs to that whole configuration.

The tables below are that Rally comparison. They do not all move the same way as the standalone SearchBench numbers. On the original paired append runs, Elasticsearch led on NOAA, HTTP logs, and NYC taxis, and Solr+Luxir led on PMC, Geopoint, and StackOverflow. When the same three corpora were sent as prebuilt native requests, Solr+Luxir led Elasticsearch on all three, and official Solr with Lucene and the security manager off appended faster than both.

The comparison to cite for all three engines together is the 17 December same-day run below. The older tables stay in the article as dated history.

## What ran

The tests used one Ryzen 9 7950X host with 16 physical cores, 124 GiB of RAM, and NVMe storage. Each engine ran alone, with an 8 GiB JVM heap and no GPU. Rally 2.13.0 used eight clients against a single Elasticsearch shard or a standalone Solr core, with no replicas or explicit force-merge. The input was seven full corpora from the Rally tracks. The local challenges use a subset of the original operations, not the entire official suite. Each bulk contained up to 5,000 documents, except PMC at 500.

For indexing, I take the slowest of the eight Rally `index-append` worker times and divide the corpus document count by it. This excludes corpus extraction, index creation, the post-append refresh or commit, and any force-merge. I keep completed indexing runs with no reported bulk errors and with the expected document count.

The numbers compare configurations, not equivalent durability contracts. Elasticsearch 9.5.6 retained `_source` and used its default request-level transaction-log durability. The Solr workload fields were generally not stored, and the Solr configsets had no update log; the adapter issued a hard commit after the timed append. Elasticsearch used its bundled JDK 27; the tested Solr build ran on JDK 22. In particular, these are **bulk-append rates**, not rates for producing equally durable, searchable indexes.

## Same-day comparison, 17 December 2026

On 17 December the three engines ran on this host, in this order for every corpus: Elasticsearch 9.5.6, then official Solr 10.1.0 with the security manager off, then Solr+Luxir with the ID tracker off (`-Dsolr.update.skipDeleteForNewIds=false`). Each engine had a fresh JVM. One engine ran at a time. Indexing used an 8 GiB heap. Queries used 8 GiB, except HTTP logs, which was queried at 32 GiB on the index that had been built at 8 GiB. An 8 GiB HTTP logs query pass aborts inside Elasticsearch on `asc_sort_timestamp`, so that pass was not run. Eight Rally clients, one shard or standalone core, zero replicas, no force-merge. `ramBufferSizeMB` stayed at the 15 December values: 4096 for Geonames, Geopoint, and NOAA; 1024 for PMC; 512 for HTTP logs, StackOverflow, and NYC taxis.

Solr+Luxir is the existing fork at `05c2a7821a` (Lucene 10.4.0), with the December `libluxir_lucene.so`. It is the fork, not Luxir rebuilt inside the Solr 10.1.0 release. After each Luxir index the segment names contained Luxir. After each Solr 10.1.0 index they did not, and that process was not pointed at the Luxir library. The security manager was off on both Solr builds. Solr 10.1.0 with the security manager on was not part of this day.

The append clock is the same one used above: the slowest of eight `index-append` workers, including adapter translation, excluding decompression, refresh, and commit. Every race indexed the full corpus with a bulk error rate of 0. Race IDs, segment counts, index sizes, and every query row are in the [17 December report](results/same-day-three-arm-2026-12-17.md).

A native Solr client does not spend that translation. Solr+Luxir should append faster than the rate in this table when an application posts Solr JSON directly. The [14 December direct load](results/native-replay-2026-12-14.md) measured that path: the JSON was prepared ahead of time, and the clock had no adapter. Solr+Luxir beat Elasticsearch there on NOAA, HTTP logs, and NYC taxis. Official Solr with the security manager off was faster than both, because that run removed the same rewrite from stock Solr as well. Query rows near 2 ms are mostly the adapter too, and a native client would not spend that time. Rows well above 2 ms are mostly server time.

| Corpus | Documents | Elasticsearch 9.5.6 | Solr 10.1.0, SM off | Solr+Luxir, tracker off | Luxir / ES append time |
|---|---:|---:|---:|---:|---:|
| Geonames | 11,396,503 | 306,104 | 206,736 | 251,706 | 1.22× |
| PMC | 574,199 | 3,389 | 3,620 | 5,900 | 0.57× |
| NOAA | 33,659,481 | 388,206 | 242,357 | 253,751 | 1.53× |
| Geopoint | 60,844,404 | 713,610 | 1,112,520 | 1,219,048 | 0.59× |
| StackOverflow | 36,062,278 | 130,437 | 123,318 | 186,639 | 0.70× |
| HTTP logs | 247,249,096 | 532,965 | 505,387 | 500,395 | 1.07× |
| NYC taxis | 165,346,692 | 362,950 | 333,880 | 294,478 | 1.23× |

Docs/s. A Luxir / ES time below `1.00×` means Solr+Luxir finished the append sooner.

Elasticsearch led the append on Geonames, NOAA, HTTP logs, and NYC taxis. Solr+Luxir led on PMC, Geopoint, and StackOverflow. Solr 10.1.0 was the fastest engine on none of the seven. It beat Elasticsearch on the PMC append (3,620 vs 3,389) and on the Geopoint append (1,112,520 vs 713,610). It beat Solr+Luxir on HTTP logs by 1.0% (505,387 vs 500,395) and on NYC taxis (333,880 vs 294,478). Solr+Luxir beat Solr 10.1.0 on Geonames (1.22×), PMC (1.63×), StackOverflow (1.51×), Geopoint (1.10×), and NOAA (1.05×).

Against Elasticsearch, one winner changed. The 8 December Geonames pair was a tie near 267,000 docs/s. On 17 December both rates moved, and Elasticsearch led, 306,104 to 251,706. PMC, Geopoint, and StackOverflow still go to Solr+Luxir. NOAA, HTTP logs, and NYC taxis still go to Elasticsearch. The NYC Solr+Luxir rate is 294,478 docs/s on the taxi bulk path, above the 11 December 252,844, and still behind both other engines.

Against Solr 10.1.0, Geopoint changed. The 15 December cross-day arithmetic had this release slightly ahead of an older Luxir run (1,092,285 vs 1,064,346). Solr 10.1.0’s same-day rate, 1,112,520, is close to that 1,092,285. The Luxir rate on this day was 1,219,048, and Solr+Luxir led. That is one pass, with Elasticsearch first and Solr+Luxir last. The 14 December `main` snapshot stays a separate build and a separate day. NOAA’s second place also moved: Solr+Luxir was slightly ahead of Solr 10.1.0 here (253,751 vs 242,357), while the earlier cross-day gap of about 5% pointed the other way. Elasticsearch led NOAA on both comparisons. HTTP logs stayed a near tie between tracker-off Solr+Luxir and Solr 10.1.0, with Elasticsearch ahead of both.

Adding the separate refresh or commit task does not change the append winner on any corpus. On Geopoint the Solr 10.1.0 commit was 37.4 s, so append plus commit is 92.1 s versus 94.0 s for Elasticsearch and 60.4 s for Solr+Luxir. The large Solr-versus-Elasticsearch append gap on that corpus shrinks to a near tie once the commit is included. Solr+Luxir remains ahead either way.

Later engines read a warmer corpus, because Elasticsearch ran first. An earlier Geonames order experiment on `main` moved a few percent when the order was reversed. The close NOAA gap, and the 10% Geopoint gap between the two Solr builds, are single observations in this order.

Sampled hit counts matched across all three engines on Geonames, PMC, NOAA, StackOverflow, NYC taxis, and HTTP logs, for every operation in the challenge. Geopoint differs by the 1–3 documents expected from these spatial filters. The bounding box was 12,416,674 on Elasticsearch and 12,416,671 on both Solr builds. Distance was 3,095,669 and 3,095,668. The polygon was 11,541,602 on Elasticsearch and 11,541,601 on Solr+Luxir. Distance-sort matched at 60,844,404. These are totals. They do not prove the same hit IDs, scores, or tie order. The spatial field under the Luxir codec is still Lucene’s BKD format.

Rows near 2 ms and about 3,000 ops/s are the adapter ceiling. That covers the Geonames term, phrase, and population and geonameid sorts on Elasticsearch and Solr+Luxir, every PMC query, and the match-all queries on StackOverflow, NYC taxis, and HTTP logs. Solr 10.1.0’s Geonames sorts are above that ceiling, at 78–113 ms, against the same totals. Where the client time clears the ceiling:

- NOAA’s eight range queries had matching totals. On the big range, p50 was 5.3 ms for Solr+Luxir, 20.5 ms for Elasticsearch, and 93.5 ms for Solr 10.1.0. On the big-range and big-term conjunction it was 7.4 ms, 53.3 ms, and 167 ms. The small conjunctions sit closer together. All eight rows are in the report.
- StackOverflow phrase `"null pointer"`: Elasticsearch 7.80 ms, Solr+Luxir 12.92 ms, Solr 10.1.0 13.60 ms, 30,584 hits each. Newest-first `sort-date`: Solr+Luxir 2.31 ms on the ceiling, Elasticsearch 24.1 ms, Solr 10.1.0 296 ms, with the full 36,062,278 documents as the total. `type:question` was 90.8 ms on Solr 10.1.0; Elasticsearch and Solr+Luxir were on the ceiling.
- NYC amount range: Solr+Luxir 9.42 ms, Elasticsearch 121 ms, Solr 10.1.0 329 ms, 105,415,641 hits each. Pickup-time sort: Solr+Luxir on the ceiling at 2.33 ms, Elasticsearch 18.2 ms, Solr 10.1.0 1,336 ms.
- Geopoint bounding box: Solr+Luxir 18.0 ms, Elasticsearch 30.7 ms, Solr 10.1.0 62.1 ms. Distance: Elasticsearch 12.8 ms, Solr+Luxir 13.4 ms, Solr 10.1.0 27.5 ms. Polygon: Elasticsearch 22.3 ms, Solr+Luxir 28.0 ms. Solr 10.1.0 returned HTTP 500. `LatLonPointSpatialField` rejects this track’s `JtsGeometry` with `UnsupportedOperationException`. Distance-sort: Solr 10.1.0 679 ms, Solr+Luxir 1,118 ms, Elasticsearch 2,542 ms.
- HTTP logs at 32 GiB. `range`: Solr+Luxir 12.7 ms, Elasticsearch 157 ms, Solr 10.1.0 414 ms, 226,905,512 hits. `200s-in-range`: Solr 10.1.0 11.4 ms, Elasticsearch 13.7 ms, Solr+Luxir 37.3 ms, 991,488 hits. `asc_sort_timestamp`: Elasticsearch 20.1 ms, Solr+Luxir on the ceiling at 2.26 ms, Solr 10.1.0 1,767 ms. The other size and status sorts are on the ceiling for Elasticsearch and Solr+Luxir, and between 1.8 s and 2.4 s on Solr 10.1.0. All eleven totals match.

## Official Solr with the security manager on, 18 December 2026

The 17 December Solr column turned the security manager off. Solr’s own default is to turn it on, on JDK 22. On 18 December I ran that default for official Solr 10.1.0 only: the same binary, configsets, `ramBufferSizeMB` values, adapter, and Rally method, with `-Djava.security.manager` and the Solr security policy on every JVM. Indexing stayed at 8 GiB. HTTP logs queries used 32 GiB on the index built at 8 GiB. Each start confirmed the manager on the command line, and no segment name contained Luxir. Full rows are in the [18 December report](results/solr-10.1.0-sm-on-2026-12-18.md).

| Corpus | Documents | Solr 10.1.0, SM on | 17 December, SM off |
|---|---:|---:|---:|
| Geonames | 11,396,503 | 180,026 | 206,736 |
| PMC | 574,199 | 3,645 | 3,620 |
| NOAA | 33,659,481 | 252,280 | 242,357 |
| Geopoint | 60,844,404 | 972,159 | 1,112,520 |
| StackOverflow | 36,062,278 | 124,289 | 123,318 |
| HTTP logs | 247,249,096 | 507,956 | 505,387 |
| NYC taxis | 165,346,692 | 343,322 | 333,880 |

Docs/s, from the same append clock. Every race indexed the full corpus with a bulk error rate of 0. This is one pass on the day after the security-manager-off run, so the two columns are not a same-day pair and the gap is not established as a security-manager effect. Geonames and Geopoint were slower with the manager on (180,026 vs 206,736, and 972,159 vs 1,112,520). PMC, StackOverflow, HTTP logs, and NYC taxis stayed within about 3%. NOAA was faster with the manager on (252,280 vs 242,357). The 15 December on/off pair, run the same day in both orders, remains the within-day record, and on Geonames that record changed winner when the order was reversed.

Sampled hit counts matched the 17 December Solr 10.1.0 counts on every operation, including the Geopoint totals that sit 1–3 documents under Elasticsearch. The polygon was again HTTP 500, `LatLonPointSpatialField` rejecting `JtsGeometry`. Query times kept the same shape. Geonames sorts were 76–113 ms. StackOverflow `sort-date` was 325 ms, against 296 ms with the manager off. The NYC amount range was 341 ms, against 329 ms. HTTP logs sorts at 32 GiB were 1.8–2.4 s.

## Earlier paired runs, 8 and 10 December

Higher documents per second is better. The ratio is Solr+Luxir elapsed time divided by Elasticsearch elapsed time; below `1.00×` means Solr finished the append task sooner.

| Corpus | Documents | Elasticsearch 9.5.6 docs/s | Solr+Luxir docs/s | Solr+Luxir / ES append time |
|---|---:|---:|---:|---:|
| Geonames | 11,396,503 | 266,745 | 267,686 | 1.00× |
| PMC | 574,199 | 3,825 | 5,955 | 0.64× |
| NOAA | 33,659,481 | 432,765 | 257,477 | 1.68× |
| Geopoint | 60,844,404 | 749,127 | 1,046,753 | 0.72× |
| StackOverflow | 36,062,278 | 139,139 | 191,626 | 0.73× |
| HTTP logs | 247,249,096 | 595,854 | 405,357 | 1.47× |
| NYC taxis | 165,346,692 | 375,715 | 210,766 | 1.78× |

These are paired runs: six corpora on 8 December 2026 and NYC taxis on 10 December. Through the Rally harness, Solr+Luxir appended faster on PMC, geopoint, and StackOverflow. Elasticsearch led on NOAA, HTTP logs, and NYC taxis. Geonames was effectively tied. Geopoint’s spatial field used Lucene’s BKD format even under the Luxir codec, so that row is not a measurement of Luxir’s point format.

The original NYC pair used the general Solr translator. A separate 11 December run with a taxi-specific adapter path reached 255,148 docs/s (648.043 s). The path still parses and serializes JSON; it specializes the ID, date, and coordinate conversion. A further instrumented run measured 252,844 docs/s (653.946 s). Neither rerun replaces the original paired result.

## How much time went into translation?

In the 11 December instrumented runs, the adapter timed the work from receipt of the complete bulk body to preparation of the Solr payload, including time queued for a Python worker and JSON encoding. It separately timed sending the Solr POST and processing its reply. The first figure isn't CPU time; the second isn't a timer inside the index writer.

| Corpus | Rally slowest append worker (s) | Median rewrite per connection (s) | Rewrite range across eight connections (s) |
|---|---:|---:|---:|
| Geonames | 42.70 | 15.98 | 15.44–16.29 |
| PMC | 92.74 | 21.10 | 18.96–22.44 |
| NOAA | 140.48 | 73.89 | 69.81–74.79 |
| Geopoint | 57.17 | 13.23 | 12.54–13.27 |
| StackOverflow | 190.14 | 60.51 | 56.93–61.99 |
| HTTP logs | 611.23 | 222.85 | 222.24–223.48 |
| NYC taxis | 653.95 | 191.63 | 189.27–196.10 |

Each rewrite figure is a per-connection total across that client’s bulks, so the eight values overlap in wall time. The ledger does not join connections to Rally worker IDs. Here is what the arithmetic looks like if you subtract the median rewrite from the slowest worker **in the same instrumented race**. The Elasticsearch reference is still the measured 8/10 December run.

| Corpus | ES measured append (s) | Luxir measured append, instrumented (s) | Luxir residual after subtraction (s) | Residual / ES time |
|---|---:|---:|---:|---:|
| Geonames | 42.72 | 42.70 | 26.72 | 0.625× |
| PMC | 150.10 | 92.74 | 71.64 | 0.477× |
| NOAA | 77.78 | 140.48 | 66.59 | 0.856× |
| Geopoint | 81.22 | 57.17 | 43.94 | 0.541× |
| StackOverflow | 259.18 | 190.14 | 129.63 | 0.500× |
| HTTP logs | 414.95 | 611.23 | 388.38 | 0.936× |
| NYC taxis | 440.09 | 653.95 | 462.32 | 1.051× |

These are sensitivity estimates, **not measured translation-free times**. Even with exact worker-to-connection joins, removing the rewrite alters when bulks reach Solr and how they compete with flushing and merging. It also leaves the rest of the harness in place. On NYC taxis, the subtraction still put Luxir behind the historical Elasticsearch result. The direct run below went the other way.

## Four configurations through Rally

Here, **stock Solr** means official Apache Solr `main` with the standard Lucene codec, pinned to `9ed28a0de3fd0b18375a642979524a33da8378bd` on 14 December 2026 (Solr 11.0.0 development build, Lucene 10.6.1). Both stock arms ran on JDK 22. The upstream source was unchanged; the benchmark configsets omit an obsolete ping handler, and the workload’s JTS dependency is from the distribution. “Stock” describes the build and codec, not the configsets or their durability defaults.

| Corpus | Elasticsearch 9.5.6 | Stock Solr, SM on | Stock Solr, SM off | Solr+Luxir |
|---|---:|---:|---:|---:|
| Geonames | 266,745 | 204,988 | 184,326 | 266,909 |
| PMC | 3,825 | 3,753 | 3,804 | 6,192 |
| NOAA | 432,765 | 235,947 | 247,398 | 239,603 |
| Geopoint | 749,127 | 1,276,365 | 1,306,312 | 1,064,346 |
| StackOverflow | 139,139 | 126,797 | 125,299 | 189,662 |
| HTTP logs | 595,854 | 518,293 | 524,672 | 404,510 |
| NYC taxis | 375,715 | 357,991 | 351,579 | 252,844 |

All cells are docs/s from the measured Rally append clock. Elasticsearch is from 8/10 December, the instrumented Solr+Luxir runs from 11 December, and official Solr from 14 December. The Solr columns include the bulk rewrite, and none of the columns includes commit or refresh. This is not a four-arm same-day experiment. SM means Java security manager. The table shows one stock run per mode and corpus; those differences do not establish an SM penalty or benefit.

Geonames originally looked like an 11.2% advantage for SM on. I [repeated the stock Rally runs in both orders](results/geonames-sm-rally-2026-12-15.md), with a fresh JVM and core each time. SM on led the first pair by 6.7%; SM off led the reverse pair by 3.2%. The first run won each pair. The original measurements are preserved in the table, but the follow-up does not support a consistent SM advantage in either direction.

The stock result changes the geopoint story. Solr+Luxir beat Elasticsearch on append, but stock Solr with SM off reached 1.31 million docs/s versus 1.06 million for Solr+Luxir in these runs. Stock also finished ahead of Solr+Luxir on HTTP logs and NYC taxis. The earlier [standard-codec controls](results/solr-lucene-sm-2026-12-11.md) ran on the same patched fork as Luxir; they are useful context, but they are not the stock baseline.

## Stable release: Apache Solr 10.1.0

The table above is the 14 December `main` snapshot (Lucene 10.6.1). The stable baseline is the official Apache Solr **10.1.0** binary, released with Lucene **10.4.0**, the same Lucene line as the Luxir fork and as Ishan’s SolrCloud base. The Solr code is the release build, not that fork and not `main`. I ran it on 15 December on JDK 22.0.2 with an 8 GiB heap, the same adapter, the same workload configsets, and one fresh JVM per arm. The archive matched Apache’s SHA-512 and verified against the Apache Solr release keys. Full clocks, race IDs, and query tables are in the [10.1.0 report](results/apache-solr-10.1.0-2026-12-15.md).

| Corpus | SM off docs/s | SM on docs/s | Order |
|---|---:|---:|---|
| Geonames | 190,755 | 165,052 | off, then on |
| PMC | 3,745 | 3,359 | on, then off |
| NOAA | 251,041 | 231,385 | off, then on |
| Geopoint | 1,092,285 | 1,000,222 | on, then off |
| StackOverflow | 123,299 | 123,897 | on, then off |
| HTTP logs | 503,350 | 498,852 | off, then on |
| NYC taxis | 335,564 | 332,867 | off, then on |

All 14 indexing arms verified the full document count, the expected bulk totals, and zero reported bulk errors. Append still includes the adapter rewrite and excludes the later hard commit. Each mode ran once. On this pass SM off was faster by 15.6% on Geonames, 11.5% on PMC, 9.2% on Geopoint, and 8.5% on NOAA. StackOverflow, HTTP logs, and NYC taxis stayed within 1%. PMC and Geopoint were faster with SM off even though that arm ran second. The earlier Geonames repeats on `main` changed winner when the order was reversed, so these gaps stay single-run observations.

Solr+Luxir was not rebuilt on 10.1.0. The three engines were measured together on 17 December, and that section is the comparison to cite. The rest of this paragraph is the earlier cross-day arithmetic, kept so this 15 December table is not silently re-ranked. On those archived clocks, Solr+Luxir leads this release on the text corpora and on Geonames: about **1.40×** on Geonames (266,909 vs 190,755), **1.65–1.68×** on PMC, and **1.50–1.54×** on StackOverflow, using the 11 December instrumented Luxir runs and the 15 December tracker-off reruns. NOAA is close (251,041 vs Luxir 239,603). In that cross-day arithmetic, Geopoint indexing favored standard Lucene (1,092,285 vs Luxir 1,064,346). The same-day run later put Solr+Luxir ahead on Geopoint. This 10.1.0 release is slower than the 14 December `main` result of 1,306,312. HTTP logs with the ID tracker off is essentially tied (503,350 vs 501,366). The older tracker-on Luxir figure of 404,510 is the configuration that lagged. Elasticsearch’s archived Rally rates still lead this release on NOAA, HTTP logs, StackOverflow, NYC taxis, and Geonames; the 15 December PMC Elasticsearch rerun (3,637) sits just under this release’s 3,745. The 15 December `main` HTTP logs pair was 523,044–531,985 docs/s. Different days and single runs, so the Lucene 10.4.0 versus 10.6.1 difference is not isolated.

Both Geopoint query races failed after the index was in place. `LatLonPointSpatialField` rejected the track’s JTS polygon (`UnsupportedOperationException` in `LatLonPointSpatialStrategy`). The indexes still verified 60,844,404 documents. That failure left no stock Geopoint query suite on 15 December. The 17 December run recorded bounding box, distance, and distance-sort for Solr 10.1.0; the polygon failed again with the same exception. Untimed count and requested sort-key checks passed for StackOverflow, PMC, NOAA, HTTP logs, and NYC taxis in both modes. On StackOverflow with SM off, the client p50 was 92.2 ms for `type:question`, 13.5 ms for the phrase, and 284 ms for newest-first. That is the same shape as official `main`. Cheap Geonames, PMC, and match-all requests stayed near the 2 ms adapter floor. Three HTTP logs p99 cells are missing from the Rally latency summary and are left blank in the report.

## What happened without the adapter?

On 14 December I ran the same direct load generator against all four configurations on the full NOAA, HTTP logs, and NYC taxis corpora. It prepared Elasticsearch NDJSON and Solr JSON ahead of time, then used eight persistent connections. The clock starts when the clients are released and stops at the last validated bulk acknowledgement. It includes file reads, HTTP, decoding and acknowledgement checks. There was no in-flight rewrite and no proxy, but each engine still received its own native payload and returned its own native response.

| Corpus | Elasticsearch 9.5.6 docs/s | Solr+Luxir docs/s | Stock Solr, SM on docs/s | Stock Solr, SM off docs/s | Solr+Luxir / ES append time |
|---|---:|---:|---:|---:|---:|
| NOAA | 371,230 | 554,280 | 444,351 | 604,425 | 0.670× |
| HTTP logs | 435,688 | 615,762 | 919,573 | 927,011 | 0.708× |
| NYC taxis | 315,432 | 350,059 | 562,553 | 581,588 | 0.901× |

In the direct runs Solr+Luxir acknowledged **1.49×, 1.41×, and 1.11×** as many documents per second as Elasticsearch, respectively. Stock Solr with SM off had the highest append rate on all three. The comparison with Rally changes more than the Solr rewrite: Elasticsearch is also on a different client path, and its measured rates changed. These rows do not assign the whole gap to translation or establish a security-manager effect. They are one run per arm, not a repeatability study.

The append boundary still matters. For NOAA, stock SM off acknowledged in 55.69 seconds versus 60.73 for Solr+Luxir. With finalization and the count check included, Solr+Luxir finished in 68.08 seconds versus 80.59 for stock SM off. Both Solr arms used a hard commit; Elasticsearch used a refresh after acknowledging with its translog durability enabled. The [full direct results](results/native-replay-2026-12-14.md) keep these clocks separate.

### How this compares with other Luxir runs

[Ishan’s SolrCloud benchmarks](https://github.com/SearchScale/solr-bench/blob/master/luxir.md#benchmarks) reported Solr+Luxir indexing 1.23× as fast as standard Lucene with SM off on Geonames, 1.59× on Enwiki, and 1.84× on e-commerce. On Geonames his Lucene-only pair took 81.9 s with SM on and 49.0 s with it off; Luxir took 39.8 s with SM off. Our archived Rally measurements also favored Luxir over standard Lucene on Geonames. The order experiment only retested the SM switch on `main`. The 10.1.0 Geonames rates, 166k–191k docs/s, still trail the archived Luxir and Elasticsearch rates near 267k. Ishan used a different Solr revision, three shards on three 16 GiB nodes, 16 clients, and an indexing clock that includes commit. Our Geonames run used one standalone core, an 8 GiB heap, eight clients, and a separate commit clock. The absolute times and SM differences are not directly comparable.

HTTP logs looked like a reversal: in our earlier Rally runs Luxir narrowly led the same-fork Lucene control, but in the direct trial it trailed official `main`. I reran all three Solr configurations with identical prepared requests, SM off, and two passes in opposite order. The ranking held in both passes: **official `main` at 927–936k docs/s, Solr+Luxir at 646–648k, and standard Lucene on the same fork at 477–481k**. In the matched run Luxir was 1.34–1.36× as fast as its own fork’s standard-Lucene control.

The two standard-Lucene arms used identical configsets. The older fork reported Lucene 10.4.0, and official `main` reported 10.6.1. Switching the baseline build was enough to flip which one beat Luxir on HTTP logs, even with the request path fixed. That comparison cannot isolate the Lucene upgrade or predict how Luxir would perform on the newer base. See the [matched HTTP logs results](results/matched-http-solr-2026-12-14.md) for both orders and the separate commit timings.

I also repeated HTTP logs through Rally on 15 December, with both builds using the same adapter, SM off, and a fresh server and core for each race. Official `main` led in both orders: **523–532k docs/s versus 399–404k for Solr+Luxir**, or **1.29–1.33×** the append throughput. All four races verified the full corpus. This confirms that the HTTP logs ranking held through Rally as well as direct replay; the rates from those two harnesses are not interchangeable. See the [paired Rally results](results/paired-rally-http-2026-12-15.md) and the [follow-up investigation](results/http-logs-ranking-investigation-2026-12-15.md).

The follow-up explained most of the Rally gap. This historical fork tracks new IDs in standalone Solr without an update log, even when the requests explicitly say `overwrite=false`. Its append path can keep inserting IDs after the intended cutoff, putting pressure on an 8 GiB heap. On the same Luxir binary and Rally setup, turning the tracker off raised throughput from **409,426 to 501,366 docs/s (+22.5%)**. The tracker-on JVM recorded 146 full GCs; the tracker-off JVM recorded none before the post-race diagnostic. Adapter rewrite time was nearly unchanged. This tracker does not run in Ishan’s SolrCloud setup. The corrected configuration was still 4–6% behind official Solr on this track, and a fresh Elasticsearch run reached **546,928 docs/s**. These are HTTP logs follow-up results, not replacements for the historical four-way table.

I also reran both text-heavy corpora with the ID tracker off on Luxir and SM off on both Solr builds. The [fresh three-arm Rally comparison](results/text-workload-review-2026-12-15.md) confirmed the indexing wins: **6,277 docs/s on PMC** (1.73× Elasticsearch, 1.76× official Solr) and **185,479 docs/s on StackOverflow** (1.41× Elasticsearch, 1.45× official Solr). Each engine ran alone and verified the full corpus. This still compares different Solr bases, not the codec alone.

## Search: where the measurements are useful

The Rally requests asked for up to ten hits and exact totals. The adapter did not return real Solr result IDs and sort values to Rally; Elasticsearch’s reply was passed through. These are client timings for the tested requests, not a benchmark of equivalent result delivery. Cheap queries clustered near two milliseconds in this harness, so differences of a few tenths of a millisecond do not establish that one engine searches faster.

There are larger differences worth verifying. On the NYC amount range, both systems reported 105,415,641 matching documents, and the paired client p50 was 120.314 ms on Elasticsearch and 9.480 ms on Solr+Luxir. Matching totals do not prove the same result order, and Elasticsearch uses a scaled numeric mapping where Solr uses a double. Conversely, Elasticsearch was faster on the StackOverflow phrase request (roughly 8 ms versus 13 ms), and the standard Lucene arms beat Luxir on geopoint distance sorting in these runs. At about 8 GiB the eight-client HTTP logs suite hit Elasticsearch’s parent circuit breaker on `asc_sort_timestamp`. The 17 December section records the matched 32 GiB pass for all three engines.

Stock Solr still has no full geopoint suite, because the polygon is rejected. Both the pinned `main` build and Solr 10.1.0 indexed the corpus, and both reject this track’s polygon in `LatLonPointSpatialField`. On 17 December, Solr 10.1.0 did finish bounding box, distance, and distance-sort; distance-sort was faster on Solr 10.1.0 than on Solr+Luxir (679 ms versus 1,118 ms). The earlier patched build’s distance-sort times belong to that build.

After the direct loads, all four configurations agreed on the sampled exact counts for NOAA, HTTP logs, and NYC taxis. They also agreed on the ordered top-ten timestamp keys for the checked HTTP and NYC sorts, including duplicate keys. That verifies the values, not the document identities or tie order. The direct checks were untimed. The eight-client Elasticsearch HTTP logs latencies are the 32 GiB rows in the 17 December section.

The text rerun added direct checks on PMC and StackOverflow. All three builds agreed on sampled exact hit counts and on the ordered top-ten timestamp values for both StackOverflow sorts. PMC searches stayed near the Rally adapter floor. On StackOverflow, the Rally newest-first p50 was **2.23 ms with Luxir, 16.17 ms on Elasticsearch and 309.17 ms on official Solr**; Elasticsearch won the `"null pointer"` phrase (**8.14 ms** versus **12.70 ms** on Luxir and **14.34 ms** on official Solr). The questions-only sort was checked but not timed. These results do not establish matching ranked hit identities or equivalent response delivery.

## What these numbers support

SearchBench is the published Luxir-versus-Lucene comparison: standalone Luxir against Elasticsearch and OpenSearch. The tables in this article are a separate experiment. Solr+Luxir was faster on some Rally workloads and slower on others. It led Elasticsearch on the three direct append tests, while stock Solr with SM off led both on that clock. The conclusions change with the request path and, for NOAA, with the point at which the timer stops. Those are useful results for choosing what to test next; they are not a ranking of the engines under identical mappings, durability, and result delivery.

The 17 December same-day run is the three-engine Rally comparison to cite. Solr+Luxir leads the append on PMC, Geopoint, and StackOverflow. Elasticsearch leads on Geonames, NOAA, HTTP logs, and NYC taxis. Solr 10.1.0 with the security manager off is 1% ahead of tracker-off Solr+Luxir on HTTP logs, ahead of it on NYC taxis, and behind it on Geonames, PMC, NOAA, Geopoint, and StackOverflow. The 18 December run is the default Solr launch, security manager on, beside the 17 December manager-off column. It is the next day and one pass. Geonames and Geopoint were slower with the manager on; the other five corpora stayed close, and NOAA was faster. The 15 December 10.1.0 suite remains the within-day security-manager on/off record. That suite is a different day from the Elasticsearch and Solr+Luxir arms, so it does not add a fourth arm to the same-day table. Neither table replaces the 14 December `main` snapshot, the direct-replay table, or a Luxir build on the 10.1.0 source.

### Measurement sources

- [SearchBench, the published Luxir benchmarks](https://yonik.com/bench/)
- [SearchBench full-text: Luxir, Elasticsearch, and OpenSearch](https://yonik.com/bench/full-text/)
- [SearchBench indexing: Luxir, Elasticsearch, and OpenSearch](https://yonik.com/bench/indexing/)
- [Same-day Elasticsearch, Solr 10.1.0, and Solr+Luxir, 17 December 2026](results/same-day-three-arm-2026-12-17.md)
- [Official Solr 10.1.0 with the security manager on, 18 December 2026](results/solr-10.1.0-sm-on-2026-12-18.md)
- [Paired Elasticsearch and Solr+Luxir Rally results](results/same-day-2026-12-08.md)
- [Measured adapter rewrite and Solr POST time](results/adapter-translation-2026-12-11.md)
- [Official Apache Solr main: SM on/off indexing and commit times](results/apache-solr-main-2026-12-14.md)
- [Apache Solr 10.1.0 stable release: SM on/off Rally baseline](results/apache-solr-10.1.0-2026-12-15.md)
- [Direct bulk replay: all 12 append and finalization clocks](results/native-replay-2026-12-14.md)
- [Matched HTTP logs replay: same-fork and official Lucene controls](results/matched-http-solr-2026-12-14.md)
- [Same-day paired Rally HTTP logs rerun](results/paired-rally-http-2026-12-15.md)
- [HTTP logs follow-up: ID tracker control and Elasticsearch rerun](results/http-logs-ranking-investigation-2026-12-15.md)
- [PMC and StackOverflow: verified three-arm indexing and query rerun](results/text-workload-review-2026-12-15.md)
- [Standard Lucene controls on the patched Solr build](results/solr-lucene-sm-2026-12-11.md)
- [Audit notes and corrections](results/publication-audit-2026-12-14.md)
