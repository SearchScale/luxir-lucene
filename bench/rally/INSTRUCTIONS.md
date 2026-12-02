# Running the Rally comparison

These steps repeat the indexing table in [results-full.md](results-full.md). Both engines are driven by the same Rally client through [adapter.py](adapter.py). Elasticsearch is proxied. Solr requests are translated.

Run one engine at a time. The measured machine had 12 cores, 31 GiB RAM, and an NVMe disk. Heap was 8 GB. The adapter starts 8 translate processes for the multi-field corpora and 4 processes for geopoint. A smaller machine will not match the table.

The search tables in the article are earlier races. The `queries-only` challenges below can repeat searches, on whatever index is currently open.

## What you need

Build Luxir, `libluxir_lucene.so`, and a Solr distribution that contains the `luxir-codec` module, as described in the repository [README](../../README.md). Solr was started with JDK 22. Elasticsearch was 9.5.6.

Also install:

- Python 3.9 or later
- Rally 2.13.0 and orjson, in a virtualenv:

```bash
cd bench/rally
python3 -m venv .venv
.venv/bin/pip install 'esrally==2.13.0' orjson
```

orjson is what the measured adapter used. Without it, `adapter.py` falls back to the standard library and the Solr races run slower than the table.

Rally downloads each corpus from `https://rally-tracks.elastic.co` on first use. Leave at least 15 GB free after the decompressed corpus and the index. HTTP logs, PMC, and StackOverflow need much more than that. `pbzip2` on `PATH` speeds decompression; Rally still runs without it.

## Files in this directory

| Path | Role |
|---|---|
| `adapter.py` | HTTP server Rally talks to |
| `tracks/*-comparable` | Rally tracks: one shard, zero replicas, `refresh_interval` -1, bulk size 5000, 8 clients |
| `configsets/` | Solr configsets the adapter selects when it creates a core |

The adapter maps the Rally index name to a configset:

| Rally index | Configset | `ramBufferSizeMB` |
|---|---|---|
| `geonames` | `geonames` | 4096 |
| `osmgeopoints` | `geopoint` | 4096 |
| `weather-data-2016` | `noaa` | 4096 |
| `logs` | `httplogs` | 512 |
| `pmc` | `pmc` | 1024 |
| `so` | `so` | 512 |

HTTP logs and StackOverflow ran out of heap at 8 GB when the RAM buffer was larger than 512. Leave those two at 512.

Workload fields are `stored=false`. Rally searches with `_source: false`, and the adapter asks Solr for `fl=none`. An empty `_source` in another client is expected.

Geopoint `location` is `LatLonPointSpatialField`. Luxir's points format is one-dimensional, so this field stays on Lucene BKD under the Luxir codec.

## 1. Solr home

Make a Solr home and copy these configsets into it. `solr.xml` from the Solr distribution is sufficient.

```bash
export SOLR_DIST=/path/to/solr/packaging/build/dev
export SOLR_HOME=/path/to/rally-solr-home
export LUXIR_LIB=/path/to/libluxir_lucene.so
export JAVA_HOME=/path/to/jdk-22

mkdir -p "$SOLR_HOME"
cp "$SOLR_DIST/server/solr/solr.xml" "$SOLR_HOME/solr.xml"
cp -a configsets "$SOLR_HOME/configsets"
```

Run that `cp` from this directory (`bench/rally`). Geonames, geopoint, NOAA, and HTTP logs load JTS with `-Dluxir.jts.lib`, set in the start command below, from `modules/sql/lib` in the Solr distribution.

## 2. Start one engine

Stop whichever engine is already up before starting the other.

Solr+Luxir, user-managed, port 8983, heap 8 GB:

```bash
cd "$SOLR_DIST"
SOLR_MODULES=luxir-codec \
SOLR_SECURITY_MANAGER_ENABLED=false \
LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
SOLR_OPTS="--enable-native-access=ALL-UNNAMED -Dluxir.lucene.library=$LUXIR_LIB -Dluxir.jts.lib=$SOLR_DIST/modules/sql/lib" \
  ./bin/solr start --user-managed --solr-home "$SOLR_HOME" -p 8983 -m 8g
```

If `libluxir_lucene.so` was built with a newer libstdc++ than the system one, put that directory on `LD_LIBRARY_PATH`.

Stop Solr with:

```bash
JAVA_HOME="$JAVA_HOME" ./bin/solr stop -p 8983
```

Elasticsearch 9.5.6, security off, heap 8 GB. In `config/elasticsearch.yml`:

```yaml
cluster.name: rally-geonames
network.host: 127.0.0.1
http.port: 9200
xpack.security.enabled: false
xpack.ml.enabled: false
```

```bash
cd /path/to/elasticsearch-9.5.6
ES_JAVA_OPTS="-Xms8g -Xmx8g" ./bin/elasticsearch -d -p /tmp/es-rally.pid
```

Stop it with `kill "$(cat /tmp/es-rally.pid)"`.

## 3. Start the adapter

The adapter listens on `127.0.0.1:19200`. Rally's report will say cluster version 7.17.0, because `GET /` on the adapter returns that version. Check the engine itself for the real version.

Proxy to Elasticsearch:

```bash
python3 adapter.py --listen 127.0.0.1:19200 --backend es --upstream http://127.0.0.1:9200
```

Translate onto Solr:

```bash
python3 adapter.py --listen 127.0.0.1:19200 --backend solr --upstream http://127.0.0.1:8983/solr
```

The Solr backend prints `adapter translate pool workers=8; geopoint bytes pool workers=4` on a 12-core machine. `--translate-workers` changes the multi-field pool. The geopoint pool stays at 4.

Confirm the listener before a race:

```bash
curl --max-time 5 -s http://127.0.0.1:19200/ | head
```

For Elasticsearch, `curl --max-time 5 -s http://127.0.0.1:9200/` should report 9.5.6.

When stopping the adapter, stop its process-pool children too. They inherit the listen socket, and a later `curl` to port 19200 will hang:

```bash
pkill -f 'adapter.py --listen 127.0.0.1:19200' || true
pkill -f 'multiprocessing.spawn' || true
```

Use `curl --max-time` against this port.

## 4. Run a race

From this directory, with the virtualenv created above:

```bash
stdbuf -oL -eL .venv/bin/esrally race \
  --track-path=tracks/geonames-comparable \
  --pipeline=benchmark-only \
  --target-hosts=127.0.0.1:19200 \
  --challenge=index-only \
  --track-params="ingest_percentage:100" \
  --on-error=abort \
  --client-options="timeout:600"
```

Point `--track-path` at the corpus you want. Run the command from `bench/rally`, so the track path and `.venv` resolve.

| Corpus | Track | Documents | Extra argument |
|---|---|---:|---|
| Geonames | `tracks/geonames-comparable` | 11,396,503 | `--track-params="ingest_percentage:100"` |
| Geopoint | `tracks/geopoint-comparable` | 60,844,404 | |
| NOAA | `tracks/noaa-comparable` | 33,659,481 | |
| HTTP logs | `tracks/http_logs-comparable` | 247,249,096 | |
| PMC | `tracks/pmc-comparable` | 574,199 | |
| StackOverflow | `tracks/so-comparable` | 36,062,278 | |

Geonames defaults to `ingest_percentage` 1. That is about 120,000 documents, not the table. The other tracks default to 100. StackOverflow hardcodes 100.

Use `--challenge=index-only` for the indexing comparison. The published Elasticsearch geonames and NOAA rows used `comparable`. Force-merge in that challenge runs after `index-append`, so the indexing time is still the append task. `comparable` then runs the searches. StackOverflow has no `comparable` challenge; its default is `index-only`.

`queries-only` searches the index already on the engine. It does not rebuild it.

Rally log lines about `/_stats/_all` and `.ml-anomalies-*` returning 404 against Solr are expected. `Cannot unload non-existent core` on the delete before create is harmless.

## 5. Read the indexing number

The ranking figure is the slowest of the eight `index-append` workers, not Rally's mean throughput and not the whole race. The whole race includes refresh and, when the JSON is not already decompressed, decompression.

After the race prints its id, search `~/.rally/logs/rally.log` for that id and for lines of this form:

```text
finished executing tasks ['index-append'] in N seconds
```

Take the largest `N`. Docs/s is the document count divided by that unrounded `N`. Refresh is a separate task. Leave it out.

Keep the race only when the bulk error rate is 0 and the document count matches the table. On Solr, read `numDocs` from the core status after refresh. A failed race is not a number.

Luxir does not appear in `/proc/<solr-pid>/maps` until a core exists, and usually not until the first update. Check after indexing. Segment files named `*_Luxir_0.*` are the codec writing the index.

## 6. Free the disk

Delete the index after you have recorded the number. The next race deletes it too, but the decompressed JSON and a large index together can fill the disk.

```bash
# Solr core name is the Rally index name
curl --max-time 60 -s "http://127.0.0.1:8983/solr/admin/cores?action=UNLOAD&core=geonames&deleteInstanceDir=true"

# Elasticsearch
curl --max-time 60 -s -X DELETE "http://127.0.0.1:9200/geonames"
```

Core names are `geonames`, `osmgeopoints`, `weather-data-2016`, `logs`, `pmc`, and `so`.
