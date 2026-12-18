# Running Luxir inside Solr

Apache Solr has always kept its index in Apache Lucene. Lucene analyzes the text, writes the segments, and runs the queries. Solr is the server in front of that library: the HTTP API, the schema, and the collection an application talks to.

[Luxir](https://luxir.org/) is a separate search engine, written in C++ by Yonik Seeley, the original author of Solr. It is built to do more search per core and per gigabyte. A work-stealing scheduler spreads indexing, merging, and query execution across cores. There is no garbage collector and no JVM heap ceiling. Segments are immutable and memory-mapped. Postings decoding, scoring, and vector distance use SIMD, and top-k queries prune with block-max bounds when the request allows it.

Standalone Luxir is already much faster than Lucene on the published [SearchBench](https://yonik.com/bench/) suite. Elasticsearch and OpenSearch are the Lucene engines in that comparison. On a 10 million document Wikipedia index, Luxir’s geometric-mean query throughput was 1.6× Elasticsearch and 2.0× OpenSearch at one connection. Indexing those documents down to one searchable segment took Luxir 19.3–19.6 seconds, against 177–190 seconds for Elasticsearch and 194–196 for OpenSearch. Those runs leave Solr out on purpose. Full-text numbers are at [yonik.com/bench/full-text](https://yonik.com/bench/full-text/), and indexing numbers are at [yonik.com/bench/indexing](https://yonik.com/bench/indexing/).

This article puts that engine inside Solr and compares it with Elasticsearch on the same work. The tool is [Rally](https://github.com/elastic/rally), which the Elasticsearch project uses for its own benchmarks, and the datasets are the public ones Rally ships. Rally speaks the Elasticsearch HTTP API, so the Solr runs go through an adapter. Rally connects to the adapter as if it were an Elasticsearch node. An Elasticsearch run is forwarded. A Solr run is rewritten, bulk by bulk and query by query, into Solr JSON and posted to one core. The Solr times below include that translation. The same adapter is a way for an Elasticsearch client to keep its requests and use Solr underneath. It serves Rally today. The plan is to publish it as its own repository.

## How the runs were set up

One machine, a Ryzen 9 7950X with 16 cores, 124 GiB of RAM, and NVMe. The GPU was idle. Each engine ran alone, with a fresh JVM, an 8 GiB heap, one shard or one standalone core, and no replicas. Bulks were 5,000 documents, except PMC at 500 because the papers are large. The indexing clock is the slowest of eight Rally workers. It includes the adapter’s rewrite and leaves out decompression, refresh, commit, and force-merge. Every corpus finished with no bulk errors and the full document count. HTTP logs was searched with a 32 GiB heap, because an 8 GiB heap cannot finish the ascending timestamp sort on Elasticsearch. That index was still built at 8 GiB.

Elasticsearch 9.5.6 and Solr+Luxir ran on 17 December. Official Solr in every table is Apache Solr 10.1.0 with Lucene 10.4.0, measured on 18 December with the Java security manager on. That is Solr’s default launch on this JDK. The manager-off pass is omitted.

These are bulk-append rates, not identical durability. Elasticsearch 9.5.6 kept `_source` and its transaction log. The Solr fields were mostly unstored, and the Solr commit happened after the timed append. A query near 2 ms is the adapter, not the engine: eight clients cannot go faster than that through this client.

## Indexing

The comparison is Solr+Luxir against Elasticsearch, with official Solr 10.1.0 in the same table. A ratio above 1× means Solr+Luxir appended more documents per second than Elasticsearch. That ratio is the 17 December pair.

Solr+Luxir leads on the three corpora where the documents are expensive to analyze: PMC by 1.74×, geopoint by 1.71×, and StackOverflow by 1.43×. Elasticsearch leads where the documents are small and the rate is already high: HTTP logs (Solr+Luxir at 0.94×), geonames (0.82×), NYC taxis (0.81×), and NOAA (0.65×). HTTP logs is the close one. Elasticsearch ran first, so Solr+Luxir read a warmer copy of the corpus, and a gap of a few percent can move. The other six are not close.

Official Solr trails Solr+Luxir on PMC, geopoint, StackOverflow, and geonames. It is ahead of Solr+Luxir on HTTP logs and NYC taxis. On NOAA, official Solr is at 252,280 and Solr+Luxir at 253,751. Official Solr is ahead of Elasticsearch on PMC and geopoint.

| Corpus | Documents | Elasticsearch | Solr 10.1.0 | Solr+Luxir | Solr+Luxir / Elasticsearch |
|---|---:|---:|---:|---:|---:|
| PMC | 574,199 | 3,389 | 3,645 | 5,900 | 1.74× |
| Geopoint | 60,844,404 | 713,610 | 972,159 | 1,219,048 | 1.71× |
| StackOverflow | 36,062,278 | 130,437 | 124,289 | 186,639 | 1.43× |
| HTTP logs | 247,249,096 | 532,965 | 507,956 | 500,395 | 0.94× |
| Geonames | 11,396,503 | 306,104 | 180,026 | 251,706 | 0.82× |
| NYC taxis | 165,346,692 | 362,950 | 343,322 | 294,478 | 0.81× |
| NOAA | 33,659,481 | 388,206 | 252,280 | 253,751 | 0.65× |

Documents per second. The last column is Solr+Luxir’s rate divided by Elasticsearch’s. The Solr 10.1.0 column is the 18 December default, security manager on.

The geopoint field is Lucene’s BKD format even under the Luxir codec, so that 1.71× is not a measurement of Luxir’s own point format.

## Queries

Lower is faster. The times are median latency. Hit totals agreed on geonames, PMC, NOAA, StackOverflow, NYC taxis, and HTTP logs. The geopoint filters differ by 1–3 boundary documents. Geonames and PMC are left out of the comparisons below: Elasticsearch and Solr+Luxir sit on the 2 ms client floor there. Official Solr’s Geonames sorts are 76–113 ms. Elasticsearch and Solr+Luxir medians are from 17 December. Official Solr medians are from 18 December.

### Where Solr+Luxir is faster

The selective filters and the two large scans are separate, so a 5 ms result is not set on the same scale as a 157 ms result.

| Query | Elasticsearch | Solr 10.1.0 | Solr+Luxir |
|---|---:|---:|---:|
| NOAA 0..30 | 20.5 ms | 92.8 ms | 5.3 ms |
| NOAA 0..30 AND US | 53.3 ms | 165 ms | 7.4 ms |
| Geopoint bounding box | 30.7 ms | 62.1 ms | 18.0 ms |

| Query | Elasticsearch | Solr 10.1.0 | Solr+Luxir |
|---|---:|---:|---:|
| HTTP logs timestamp range | 157 ms | 353 ms | 12.7 ms |
| NYC taxi amount | 121 ms | 341 ms | 9.42 ms |

The wide ranges cover 226,905,512 HTTP logs documents and 105,415,641 taxi fares.

Solr+Luxir takes 5.3 ms on the wide NOAA temperature range against 20.5 ms, and 7.4 ms against 53.3 ms when that range is combined with a US station. Official Solr takes 92.8 ms and 165 ms on those two. The geopoint bounding box is 18.0 ms against 30.7 ms, and 62.1 ms on official Solr. On the two large scans Solr+Luxir is about 12× faster than Elasticsearch: 12.7 ms against 157 ms, and 9.42 ms against 121 ms. Official Solr takes 353 ms and 341 ms.

| Query | Elasticsearch | Solr 10.1.0 | Solr+Luxir |
|---|---:|---:|---:|
| Sort 60,844,404 points by distance | 2,542 ms | 682 ms | 1,118 ms |

All three return 60,844,404 hits. Sorting every geopoint by distance takes official Solr 682 ms, Solr+Luxir 1,118 ms, and Elasticsearch 2,542 ms.

### Where Elasticsearch is faster

| Query | Elasticsearch | Solr 10.1.0 | Solr+Luxir |
|---|---:|---:|---:|
| Geopoint 400 km | 12.8 ms | 28.1 ms | 13.4 ms |
| Geopoint polygon | 22.3 ms | rejected | 28.0 ms |
| StackOverflow phrase | 7.80 ms | 13.99 ms | 12.92 ms |
| HTTP logs status 200 | 13.7 ms | 10.7 ms | 37.3 ms |

The 400 km distance query is a near tie between Elasticsearch and Solr+Luxir, 12.8 ms against 13.4 ms. Official Solr takes 28.1 ms. The polygon is close too, 22.3 ms against 28.0 ms. Official Solr rejects that polygon: `LatLonPointSpatialField` does not support the JTS shape, and the request returns HTTP 500. Elasticsearch leads the StackOverflow phrase “null pointer”, 7.80 ms against 12.92 ms for Solr+Luxir and 13.99 ms for official Solr, on 30,584 hits. On the HTTP logs status-200 filter, 991,488 hits, official Solr takes 10.7 ms, Elasticsearch 13.7 ms, and Solr+Luxir 37.3 ms.

### Sorts the client cannot time below 2.3 ms

Solr+Luxir finishes these at the adapter floor.

| Sort | Elasticsearch | Solr 10.1.0 | Solr+Luxir |
|---|---:|---:|---:|
| StackOverflow, newest first | 24.1 ms | 325 ms | 2.31 ms |
| NYC taxis, pickup time | 18.2 ms | 1,288 ms | 2.33 ms |
| HTTP logs, timestamp ascending | 20.1 ms | 1,776 ms | 2.26 ms |

The StackOverflow sort covers all 36,062,278 posts. The other two agreed on hit count. Elasticsearch is in the tens of milliseconds. The 2.3 ms Solr+Luxir figures are the client ceiling, not a measured server latency. Official Solr takes 325 ms, 1,288 ms, and 1,776 ms.

## What to take from it

SearchBench is standalone Luxir against Lucene. The numbers here are a different experiment: Luxir behind Solr’s API, driven by Elasticsearch’s own benchmark through a translation layer. Official Solr in the tables is the 18 December default launch, security manager on.

Solr+Luxir appends faster than Elasticsearch on PMC, geopoint, and StackOverflow. Elasticsearch appends faster on geonames, NOAA, HTTP logs, and NYC taxis. Official Solr appends faster than Elasticsearch on PMC and geopoint, and faster than Solr+Luxir on HTTP logs and NYC taxis. On queries, Solr+Luxir leads the wide NOAA ranges, the bounding box, and the two large scans. Official Solr leads the distance sort, at 682 ms. Elasticsearch leads the phrase and, by a small margin against Solr+Luxir, the polygon and the 400 km filter. The three sorts in the last table are already as fast as the client can measure on Solr+Luxir.

A client that already speaks Solr would not pay the adapter. Queries that land near 2 ms are waiting on that client.
