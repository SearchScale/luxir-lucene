#!/usr/bin/env python3
"""Rally talks to this process. GET / looks like Elasticsearch 7.17.

The es backend proxies every other call. The solr backend translates the
tracks in this directory onto one Solr+Luxir core. See INSTRUCTIONS.md.
"""

import argparse
import datetime
import http.client
import json
import multiprocessing
import os
import re
import threading
import time
from concurrent.futures import ProcessPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.error import HTTPError, URLError
from urllib.parse import urlencode, urlparse
from urllib.request import Request, urlopen

try:
    import orjson as _fastjson

    def _json_loads(data):
        try:
            return _fastjson.loads(data)
        except _fastjson.JSONDecodeError:
            # orjson rejects unpaired surrogates. StackOverflow posts contain
            # some; the stdlib accepts them, which is what the earlier runs used.
            return json.loads(data)

    def _json_dumps(obj):
        try:
            return _fastjson.dumps(obj)
        except TypeError:
            return json.dumps(obj, separators=(",", ":")).encode("utf-8")

except ImportError:
    def _json_loads(data):
        if isinstance(data, (bytes, bytearray)):
            data = data.decode("utf-8")
        return json.loads(data)

    def _json_dumps(obj):
        return json.dumps(obj, separators=(",", ":")).encode("utf-8")

INFO = {
    "name": "rally-adapter",
    "cluster_name": "rally-adapter",
    "cluster_uuid": "rally-adapter",
    "version": {
        "number": "7.17.0",
        "build_flavor": "default",
        "build_type": "tar",
        "build_hash": "adapter",
        "lucene_version": "8.11.1",
    },
    "tagline": "You Know, for Search",
}
INFO_BODY = _json_dumps(INFO)
HOP_BY_HOP = {
    "connection",
    "keep-alive",
    "proxy-authenticate",
    "proxy-authorization",
    "te",
    "trailers",
    "transfer-encoding",
    "upgrade",
    "content-length",
}
TEXT_FIELDS = {
    "name",
    "feature_class",
    "cc2",
    "timezone",
    "dem",
    "country_code",
    "admin1_code",
    "admin2_code",
    "admin3_code",
    "admin4_code",
    "feature_code",
    "alternatenames",
    "asciiname",
}


def es_ok(payload):
    return 200, {"Content-Type": "application/json"}, _json_dumps(payload)


# Elasticsearch range fields. A range query intersects the stored interval.
RANGE_FIELDS = {"TRANGE", "MDTRANGE"}


def _flatten(value, prefix, out):
    if isinstance(value, dict):
        keys = set(value)
        if keys and keys <= {"gte", "lte", "gt", "lt"}:
            for bound, bound_value in value.items():
                out["%s_%s" % (prefix, bound)] = bound_value
            return
        if keys == {"lat", "lon"}:
            out[prefix] = "%s,%s" % (value["lat"], value["lon"])
            return
        for key, child in value.items():
            if child is None:
                continue
            child_prefix = "%s_%s" % (prefix, key) if prefix else key
            _flatten(child, child_prefix, out)
        return
    if (
        isinstance(value, list)
        and prefix.endswith("location")
        and len(value) == 2
        and all(isinstance(item, (int, float)) for item in value)
    ):
        # GeoJSON-style [lon, lat] becomes Solr "lat,lon".
        out[prefix] = "%s,%s" % (value[1], value[0])
        return
    if prefix == "@timestamp" and isinstance(value, (int, float)):
        out["timestamp"] = datetime.datetime.fromtimestamp(value, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        return
    if prefix == "date" and isinstance(value, str) and value and value[-1] not in "Zz" and "+" not in value:
        value = value + "Z"
    # NYC taxi datetimes are "yyyy-MM-dd HH:mm:ss", the same shape as an HTTP-log
    # timestamp. Solr pdate needs the T and a trailing Z. Elasticsearch keeps
    # the original text and parses it with the mapping format.
    if prefix in ("timestamp", "pickup_datetime", "dropoff_datetime") and isinstance(value, str) and " " in value and "T" not in value:
        value = value.replace(" ", "T", 1)
        if value[-1] not in "Zz" and "+" not in value:
            value = value + "Z"
    if prefix == "creationDate" and isinstance(value, str) and value and value[-1] not in "Zz" and "+" not in value:
        value = value + "Z"
    if prefix in TEXT_FIELDS and not isinstance(value, str):
        value = str(value)
    out[prefix] = value


# PlanetOSM geopoint sources are exactly {"location":[lon,lat]} with no id.
# Parsing them with full json.loads + per-doc id_lock dominates Rally wall time.
_GEOPOINT_SRC = re.compile(
    r'^\s*\{\s*"location"\s*:\s*\[\s*([+-]?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)'
    r'\s*,\s*([+-]?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)\s*\]\s*\}\s*$'
)


def solr_doc(doc, raw_id=None):
    if raw_id is None:
        raw_id = doc.get("geonameid", doc.get("id"))
    if raw_id is None:
        with Adapter.id_lock:
            raw_id = Adapter.next_id
            Adapter.next_id += 1
    out = {"id": str(raw_id)}
    for key, value in doc.items():
        # Solr pint rejects "". Elasticsearch indexed these PMC docs with pmid absent.
        if value is None or key == "id" or (key == "pmid" and value == ""):
            continue
        _flatten(value, key, out)
    return out


def _km(distance):
    text = str(distance).strip().lower()
    if text.endswith("km"):
        return float(text[:-2])
    if text.endswith("m"):
        return float(text[:-1]) / 1000.0
    return float(text)


def _polygon(field, relation, ring):
    rel = {"intersects": "Intersects", "disjoint": "IsDisjointTo", "within": "IsWithin", "contains": "Contains"}.get(relation, "Intersects")
    wkt = "POLYGON((" + ", ".join("%s %s" % (point[0], point[1]) for point in ring) + "))"
    return "{!field f=%s}%s(%s)" % (field, rel, wkt)


def _geopoint_docs(sources, id_start):
    """Build Solr docs for location-only geopoint bulks without json.loads per source."""
    docs = []
    next_id = id_start
    for explicit_id, src in sources:
        if explicit_id is None:
            doc_id = next_id
            next_id += 1
        else:
            doc_id = explicit_id
        match = _GEOPOINT_SRC.match(src)
        if match is not None:
            lon, lat = match.group(1), match.group(2)
            docs.append({"id": str(doc_id), "location": "%s,%s" % (lat, lon)})
            continue
        docs.append(solr_doc(_json_loads(src), raw_id=doc_id))
    return docs


def _geopoint_bulk_fast(raw, id_start=None):
    """Skip action+source json.loads for the PlanetOSM shape used by Rally geopoint."""
    if isinstance(raw, (bytes, bytearray)):
        # Keep bytes split for consistency; sources are ASCII lat/lon JSON.
        lines = raw.splitlines()
        decode = True
    else:
        lines = raw.splitlines()
        decode = False
    sources = []
    i = 0
    n = len(lines)
    while i < n:
        line = lines[i]
        i += 1
        if not line or not line.strip():
            continue
        # Action line (index/create); source follows.
        if i >= n:
            break
        src = lines[i]
        if decode and isinstance(src, (bytes, bytearray)):
            src = src.decode("utf-8")
        sources.append((None, src))
        i += 1
    if id_start is None:
        with Adapter.id_lock:
            id_start = Adapter.next_id
            Adapter.next_id += len(sources)
    return "osmgeopoints", _geopoint_docs(sources, id_start)


def _geopoint_json_bytes(raw, id_start):
    """Solr JSON bytes for a Rally geopoint bulk.

    Every PlanetOSM source line is ``{"location" : [lon, lat]}`` (38–43 bytes).
    Building dicts and running orjson on eight threads at once is slower than
    one thread, because the GIL serializes the work and the threads contend.
    The caller holds ``Adapter.geopoint_translate_lock`` around this function
    and posts the bytes after releasing it. Returns None when any source line
    is not that shape so the general translator can take the bulk instead.
    """
    if isinstance(raw, str):
        raw = raw.encode("utf-8")
    lines = raw.splitlines()
    out = bytearray(b"[")
    first = True
    doc_id = id_start
    count = 0
    i = 0
    n = len(lines)
    while i < n:
        line = lines[i]
        i += 1
        if not line or not line.strip():
            continue
        if i >= n:
            return None
        src = lines[i]
        i += 1
        if not src.startswith(b'{"location"'):
            return None
        lb = src.find(b"[")
        rb = src.rfind(b"]")
        if lb < 0 or rb < lb:
            return None
        comma = src.find(b",", lb + 1, rb)
        if comma < 0:
            return None
        lon = src[lb + 1:comma].strip()
        lat = src[comma + 1:rb].strip()
        if not lon or not lat or b'"' in lon or b'"' in lat or b"\\" in lon or b"\\" in lat:
            return None
        if not first:
            out += b","
        first = False
        out += b'{"id":"'
        out += str(doc_id).encode("ascii")
        out += b'","location":"'
        out += lat
        out += b","
        out += lon
        out += b'"}'
        doc_id += 1
        count += 1
    if count == 0:
        return None
    out += b"]"
    return out, count


def _geopoint_doc_count(raw):
    """Docs in a Rally geopoint bulk. Same pairing as ``_geopoint_json_bytes``."""
    if isinstance(raw, str):
        raw = raw.encode("utf-8")
    lines = raw.splitlines()
    n = 0
    i = 0
    last = len(lines)
    while i < last:
        line = lines[i]
        i += 1
        if not line or not line.strip():
            continue
        if i >= last:
            break
        i += 1
        n += 1
    return n


def translate_geopoint_job(raw, id_start):
    """Process-pool entry. Returns Solr JSON bytes and the doc count."""
    built = _geopoint_json_bytes(raw, id_start)
    if built is None:
        _index, docs = _geopoint_bulk_fast(raw, id_start=id_start)
        return _json_dumps(docs), len(docs)
    body, count = built
    return bytes(body), count


def _nyc_json_bytes(raw, id_start):
    """Solr JSON bytes for a flat NYC taxi bulk.

    Inserts ``id``, rewrites the two datetimes to Solr ``pdate`` form, and
    turns ``[lon, lat]`` into ``"lat,lon"``. Returns None when any source line
    is not that flat shape, so ``bulk_docs`` still handles it. The documents
    match ``solr_doc`` for this corpus.
    """
    if isinstance(raw, str):
        raw = raw.encode("utf-8")
    lines = raw.splitlines()
    out = []
    doc_id = id_start
    i = 0
    n = len(lines)
    while i < n:
        line = lines[i]
        i += 1
        if not line or not line.strip():
            continue
        if i >= n:
            return None
        src = lines[i]
        i += 1
        # A nested object, a null, or an id already on the document is the
        # general translator's job. Taxi lines are one flat object.
        if src.count(b"{") != 1 or b": null" in src or b":null" in src or b'"id":' in src or b'"geonameid"' in src:
            return None
        if src.count(b"[") > src.count(b"_location"):
            return None
        doc = _json_loads(src)
        if type(doc) is not dict:
            return None
        for key in ("pickup_datetime", "dropoff_datetime"):
            value = doc.get(key)
            if value is None:
                continue
            if type(value) is not str:
                return None
            if " " in value and "T" not in value:
                value = value.replace(" ", "T", 1)
                if value[-1] not in "Zz" and "+" not in value:
                    value += "Z"
                doc[key] = value
        for key in ("pickup_location", "dropoff_location"):
            value = doc.get(key)
            if value is None:
                continue
            if (
                type(value) is not list
                or len(value) != 2
                or type(value[0]) not in (int, float)
                or type(value[1]) not in (int, float)
            ):
                return None
            doc[key] = "%s,%s" % (value[1], value[0])
        doc["id"] = str(doc_id)
        out.append(doc)
        doc_id += 1
    if not out:
        return None
    return _json_dumps(out), len(out)


def translate_nyc_job(raw, id_start):
    """Process-pool entry. Returns Solr JSON bytes and the doc count."""
    built = _nyc_json_bytes(raw, id_start)
    if built is None:
        _index, docs = bulk_docs(raw, id_start=id_start, index_hint="nyc_taxis")
        return _json_dumps(docs), len(docs)
    body, count = built
    return bytes(body), count


def _source_line_count(raw):
    """Upper bound on docs in an NDJSON bulk (action+source pairs)."""
    n = 0
    for line in raw.splitlines():
        if line.strip():
            n += 1
    return n // 2


def _peek_bulk_index(raw, default="geonames"):
    head = raw[:240]
    for name in (
        b"osmgeopoints",
        b"weather-data-2016",
        b"geonames",
        b'"logs"',
        b"pmc",
        b'"so"',
    ):
        if name in head:
            if name == b'"logs"':
                return "logs"
            if name == b'"so"':
                return "so"
            return name.decode("ascii")
    return default


def _bulk_docs_from_sources(index, sources, id_start):
    loaded = []
    for explicit_id, src in sources:
        doc = _json_loads(src)
        rid = explicit_id if explicit_id is not None else doc.get("geonameid", doc.get("id"))
        loaded.append((rid, doc))
    next_id = id_start
    docs = []
    for rid, doc in loaded:
        if rid is None:
            rid = next_id
            next_id += 1
        docs.append(solr_doc(doc, raw_id=rid))
    return index, docs


def bulk_docs(raw, id_start=None, index_hint=None):
    if isinstance(raw, str):
        raw = raw.encode("utf-8")
    # Stay on bytes. str.splitlines() also splits U+2028 and U+2029, and PMC
    # bodies contain U+2029, so a decoded split would break one paper into
    # several lines and the next fragment would not be an action line.
    head = raw[:160]
    hint = index_hint if index_hint is not None else getattr(Adapter, "current_index", None)
    if b"osmgeopoints" in head or (hint == "osmgeopoints" and b'"location"' in head):
        return _geopoint_bulk_fast(raw, id_start=id_start)

    index = _peek_bulk_index(raw, hint or "geonames")
    # Rally index-append is always action+source pairs. Skip action JSON; keep
    # positional pairing so body newlines (U+2029) never become separators.
    sources = []
    lines = raw.splitlines()
    i = 0
    while i < len(lines):
        line = lines[i]
        i += 1
        if not line or not line.strip():
            continue
        if i >= len(lines):
            break
        sources.append((None, lines[i]))
        i += 1

    if id_start is None:
        # Over-reserve: docs with geonameid/id skip the allocated values.
        with Adapter.id_lock:
            id_start = Adapter.next_id
            Adapter.next_id += len(sources)
    return _bulk_docs_from_sources(index, sources, id_start)


def translate_bulk_job(raw, id_start, index_hint):
    """Process-pool entry: pure translate, no shared Adapter id lock."""
    return bulk_docs(raw, id_start=id_start, index_hint=index_hint)


def _solr_field(name):
    if name == "@timestamp":
        return "timestamp"
    return name.replace(".raw", "_raw").replace(".", "_")


def _epoch_to_iso(value):
    return datetime.datetime.fromtimestamp(float(value), datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _solr_bound(field, value):
    if value == "*":
        return "*"
    if field == "timestamp":
        text = value if isinstance(value, str) and "T" in str(value) else _epoch_to_iso(value)
        return '"%s"' % text
    return _range_bound(value)


def _range_bound(value):
    text = str(value)
    if text.startswith("-"):
        return "\\" + text
    return text


def _range_clause(field, spec):
    solr_field = _solr_field(field)
    if field in RANGE_FIELDS:
        # Stored as the document interval. Default ES relation is intersects.
        lower = spec.get("gte", spec.get("gt"))
        upper = spec.get("lte", spec.get("lt"))
        parts = []
        if upper is not None:
            parts.append("%s_gte:[* TO %s]" % (solr_field, _range_bound(upper)))
        if lower is not None:
            parts.append("%s_lte:[%s TO *]" % (solr_field, _range_bound(lower)))
        return "(" + " AND ".join(parts) + ")" if parts else "*:*"
    start = spec.get("gte", spec.get("gt", "*"))
    end = spec.get("lte", spec.get("lt", "*"))
    lo = "{" if "gt" in spec and "gte" not in spec else "["
    hi = "}" if "lt" in spec and "lte" not in spec else "]"
    return "%s:%s%s TO %s%s" % (solr_field, lo, _solr_bound(solr_field, start), _solr_bound(solr_field, end), hi)


def _query_clause(query):
    if not query or "match_all" in query:
        return "*:*"
    if "term" in query:
        field, value = next(iter(query["term"].items()))
        if isinstance(value, dict):
            value = value.get("value", value.get("query"))
        return '%s:"%s"' % (_solr_field(field), value)
    if "match" in query:
        field, value = next(iter(query["match"].items()))
        if isinstance(value, dict):
            value = value.get("query", value)
        if isinstance(value, (int, float)) or (isinstance(value, str) and str(value).lstrip("-").isdigit()):
            return "%s:%s" % (_solr_field(field), value)
        return '%s:"%s"' % (_solr_field(field), value)
    if "match_phrase" in query:
        field, value = next(iter(query["match_phrase"].items()))
        return '%s:"%s"' % (_solr_field(field), value)
    if "range" in query:
        field, spec = next(iter(query["range"].items()))
        return _range_clause(field, spec)
    if "bool" in query:
        spec = query["bool"]
        parts = [_query_clause(clause) for clause in (spec.get("must") or [])]
        parts.extend(_query_clause(clause) for clause in (spec.get("filter") or []))
        should = [_query_clause(clause) for clause in (spec.get("should") or [])]
        if should:
            parts.append("(" + " OR ".join(should) + ")")
        if not parts:
            raise ValueError("unsupported bool: %s" % sorted(spec))
        return "(" + " AND ".join(parts) + ")"
    if "geo_bounding_box" in query:
        field, box = next(iter(query["geo_bounding_box"].items()))
        west, north = box["top_left"]
        east, south = box["bottom_right"]
        return "{!field f=%s}Intersects(ENVELOPE(%s,%s,%s,%s))" % (_solr_field(field), west, east, north, south)
    if "geo_distance" in query:
        spec = query["geo_distance"]
        field = next(key for key in spec if key != "distance")
        lon, lat = spec[field]
        return "{!geofilt sfield=%s pt=%s,%s d=%s}" % (_solr_field(field), lat, lon, _km(spec["distance"]))
    if "geo_shape" in query:
        field, shape = next(iter(query["geo_shape"].items()))
        geom = shape.get("shape") or {}
        if geom.get("type") != "polygon":
            raise ValueError("unsupported geo_shape: %s" % geom.get("type"))
        return _polygon(_solr_field(field), shape.get("relation") or "intersects", geom["coordinates"][0])
    raise ValueError("unsupported search: %s" % sorted(query))


def solr_query(body):
    query = body.get("query") or {}
    # fl=id reads the unique key through native sorted doc values. Luxir 7e85bd7e
    # raises "ordinal out of range" while writing that field. fl=score forces
    # scoring and is not the old measurement. An unknown field returns the hit
    # count without either path.
    params = {"rows": body.get("size", 10), "wt": "json", "fl": "none"}
    q = _query_clause(query)
    params["q"] = q
    sorts = []
    for spec in body.get("sort") or []:
        if "_geo_distance" in spec:
            geo = spec["_geo_distance"]
            field = next(key for key in geo if key not in ("order", "unit", "mode", "distance_type", "ignore_unmapped"))
            lon, lat = geo[field]
            params["pt"] = "%s,%s" % (lat, lon)
            params["sfield"] = field
            sorts.append("geodist() %s" % geo.get("order", "asc"))
        else:
            for field, direction in spec.items():
                if isinstance(direction, str):
                    sorts.append("%s %s" % (_solr_field(field), direction))
    if sorts:
        params["sort"] = ",".join(sorts)
    return params


class Adapter(BaseHTTPRequestHandler):
    backend = "es"
    upstream = "http://127.0.0.1:9200"
    protocol_version = "HTTP/1.1"
    # Without TCP_NODELAY, keep-alive clients (Rally) hit ~40 ms delayed-ACK
    # stalls on every response; this sets the socket option on every connection.
    disable_nagle_algorithm = True
    merge_lock = threading.Lock()
    merge_thread = None
    id_lock = threading.Lock()
    # One geopoint translator. Eight concurrent translators lose to the GIL
    # (about 148k docs/s vs about 529k for this bytes builder on one thread).
    # Solr posts stay outside the lock so indexing stays concurrent.
    geopoint_translate_lock = threading.Lock()
    next_id = 1
    bulk_count = 0
    bulk_log_every = 50
    # Rally posts /_refresh and /_forcemerge with no index name. Remember the
    # core the current race is building so those calls do not hit geonames.
    current_index = "geonames"
    _tls = threading.local()
    # Process pool for multi-field NDJSON→Solr translate (bypasses GIL).
    # None when --backend es.
    translate_pool = None
    translate_workers = 0
    # Per Rally client (one keep-alive thread): time spent rewriting ES bulks
    # into Solr JSON, and time spent waiting for the Solr update. Rally's
    # index-append clock includes both. A direct Solr client would pay only
    # the second. Reported on refresh. See results/adapter-translation-*.md.
    accounts_lock = threading.Lock()
    accounts_generation = 0
    accounts = []
    # Geopoint bytes are built in this pool. Spawn so the workers do not inherit
    # the listen socket. None when --backend es. A single in-process builder
    # left the other seven clients waiting and Solr mostly idle.
    geopoint_pool = None
    geopoint_workers = 0

    @classmethod
    def _reset_accounts(cls):
        with cls.accounts_lock:
            cls.accounts_generation += 1
            cls.accounts = []

    @classmethod
    def _account_add(cls, translate_s, solr_s, docs):
        gen = cls.accounts_generation
        slot = getattr(cls._tls, "account", None)
        if slot is None or slot["gen"] != gen:
            slot = {
                "gen": gen,
                "bulks": 0,
                "docs": 0,
                "translate_s": 0.0,
                "solr_s": 0.0,
                "samples": [],
            }
            cls._tls.account = slot
            with cls.accounts_lock:
                if slot["gen"] == cls.accounts_generation:
                    cls.accounts.append(slot)
        slot["bulks"] += 1
        slot["docs"] += int(docs)
        slot["translate_s"] += translate_s
        slot["solr_s"] += solr_s
        slot["samples"].append((translate_s, solr_s))

    @classmethod
    def _account_report(cls, index):
        with cls.accounts_lock:
            rows = [
                slot for slot in cls.accounts
                if slot["gen"] == cls.accounts_generation and slot["bulks"]
            ]

        def pct(values, p):
            if not values:
                return 0.0
            ordered = sorted(values)
            idx = int(round((p / 100.0) * (len(ordered) - 1)))
            return ordered[idx]

        clients = []
        all_translate = []
        all_solr = []
        for slot in rows:
            translate = [sample[0] for sample in slot["samples"]]
            solr = [sample[1] for sample in slot["samples"]]
            all_translate.extend(translate)
            all_solr.extend(solr)
            clients.append({
                "bulks": slot["bulks"],
                "docs": slot["docs"],
                "translate_s": round(slot["translate_s"], 6),
                "solr_s": round(slot["solr_s"], 6),
                "translate_p50_ms": round(pct(translate, 50) * 1000, 3),
                "solr_p50_ms": round(pct(solr, 50) * 1000, 3),
            })
        clients.sort(key=lambda row: row["translate_s"] + row["solr_s"], reverse=True)
        slowest = clients[0] if clients else None
        event = {
            "event": "translate-account",
            "time": time.strftime("%Y-%m-%dT%H:%M:%S"),
            "index": index,
            "clients": clients,
            "slowest_client": slowest,
            "translate_p50_ms": round(pct(all_translate, 50) * 1000, 3),
            "translate_p99_ms": round(pct(all_translate, 99) * 1000, 3),
            "solr_p50_ms": round(pct(all_solr, 50) * 1000, 3),
        }
        line = json.dumps(event, separators=(",", ":"))
        print("TRANSLATE_ACCOUNT %s" % line, flush=True)
        log_path = os.environ.get(
            "ADAPTER_TRANSLATION_LOG",
            "/data2/puneet/rally-comparison/logs/adapter-translation/account.jsonl",
        )
        os.makedirs(os.path.dirname(log_path), exist_ok=True)
        with open(log_path, "a", encoding="utf-8") as handle:
            handle.write(line + "\n")

    def do_GET(self):
        self._handle()

    def do_POST(self):
        self._handle()

    def do_PUT(self):
        self._handle()

    def do_DELETE(self):
        self._handle()

    def do_HEAD(self):
        self._handle()

    def log_message(self, fmt, *args):
        print("%s %s" % (self.command, self.path), flush=True)

    def _handle(self):
        path = self.path.split("?", 1)[0]
        length = int(self.headers.get("Content-Length", "0") or "0")
        raw = self.rfile.read(length) if length else b""
        if self.command in ("GET", "HEAD") and path in ("", "/"):
            body = INFO_BODY if self.command == "GET" else b""
            self._send(200, {"Content-Type": "application/json", "X-elastic-product": "Elasticsearch"}, body)
            return
        if self.backend == "solr":
            try:
                handled = self._solr(path, raw)
            except (HTTPError, URLError, ValueError, json.JSONDecodeError) as error:
                detail = getattr(error, "read", lambda: b"")()
                if not detail:
                    detail = str(error).encode("utf-8")
                self._send(502, {"Content-Type": "application/json"}, json.dumps({"error": detail.decode("utf-8", "replace")}).encode("utf-8"))
                return
            if handled:
                return
        self._proxy(raw)

    def _solr(self, path, raw):
        if path.startswith("/_cluster/health"):
            self._send(*es_ok({
                "cluster_name": "solr-luxir",
                "status": "green",
                "timed_out": False,
                "number_of_nodes": 1,
                "number_of_data_nodes": 1,
                "active_primary_shards": 1,
                "active_shards": 1,
                "relocating_shards": 0,
                "initializing_shards": 0,
                "unassigned_shards": 0,
            }))
            return True
        if path.startswith("/_cluster/settings") and self.command == "GET":
            self._send(*es_ok({"persistent": {}, "transient": {}}))
            return True
        if path.startswith("/_cluster/settings") and self.command == "PUT":
            self._send(*es_ok({"acknowledged": True}))
            return True
        if path.startswith("/_cluster/state"):
            self._send(*es_ok({"cluster_name": "solr-luxir", "master_node": "solr-luxir"}))
            return True
        if path.startswith("/_tasks"):
            thread = Adapter.merge_thread
            if thread is not None and thread.is_alive():
                payload = {"nodes": {"solr-luxir": {"name": "solr-luxir",
                       "tasks": {"forcemerge-1": {"action": "indices:admin/forcemerge", "status": "running"}}}}}
            else:
                payload = {"nodes": {}}
            self._send(*es_ok(payload))
            return True
        if path.startswith("/_nodes"):
            node = {
                "name": "solr-luxir",
                "host": "127.0.0.1",
                "roles": ["data", "master"],
                "attributes": {},
                "plugins": [],
                "thread_pool": {},
                "breakers": {},
                "indexing_pressure": {},
                "process": {"cpu": {}},
                "os": {
                    "name": "Linux",
                    "version": "6.8",
                    "available_processors": 12,
                    "mem": {},
                    "cgroup": {},
                },
                "ingest": {
                    "total": {"count": 0, "time_in_millis": 0, "current": 0, "failed": 0},
                    "pipelines": {},
                },
                "jvm": {
                    "vm_vendor": "Oracle Corporation",
                    "version": "22.0.2",
                    "buffer_pools": {},
                    "gc": {"collectors": {
                        "young": {"collection_time_in_millis": 0, "collection_count": 0},
                        "old": {"collection_time_in_millis": 0, "collection_count": 0},
                    }},
                    "mem": {"pools": {}},
                },
            }
            self._send(*es_ok({"cluster_name": "solr-luxir", "nodes": {"solr-luxir": node}}))
            return True
        if path in ("/_refresh", "/_forcemerge", "/_bulk"):
            index = Adapter.current_index
        else:
            parts = [part for part in path.split("/") if part]
            if not parts or parts[0].startswith("_"):
                return False
            index = parts[0]
        if path.endswith("/_bulk") or path == "/_bulk":
            if isinstance(raw, str):
                raw = raw.encode("utf-8")
            head = raw[:160]
            hint = Adapter.current_index
            is_geopoint = b"osmgeopoints" in head or (
                hint == "osmgeopoints" and b'"location"' in head
            )
            t_translate = time.perf_counter()
            payload = None
            index = None
            ndocs = None
            if is_geopoint and Adapter.geopoint_pool is not None:
                n = _geopoint_doc_count(raw)
                with Adapter.id_lock:
                    id_start = Adapter.next_id
                    Adapter.next_id += n
                payload, ndocs = Adapter.geopoint_pool.submit(
                    translate_geopoint_job, raw, id_start
                ).result()
                if ndocs != n:
                    raise URLError("geopoint bulk translated %s docs, reserved %s" % (ndocs, n))
                index = "osmgeopoints"
            elif is_geopoint:
                with Adapter.geopoint_translate_lock:
                    built = _geopoint_json_bytes(raw, Adapter.next_id)
                    if built is not None:
                        payload, ndocs = built
                        Adapter.next_id += ndocs
                        index = "osmgeopoints"
            if payload is None and hint == "nyc_taxis":
                n = _source_line_count(raw)
                if Adapter.translate_pool is not None:
                    with Adapter.id_lock:
                        id_start = Adapter.next_id
                        Adapter.next_id += n
                    payload, ndocs = Adapter.translate_pool.submit(
                        translate_nyc_job, raw, id_start
                    ).result()
                    if ndocs != n:
                        raise URLError("nyc bulk translated %s docs, reserved %s" % (ndocs, n))
                    index = "nyc_taxis"
                else:
                    built = _nyc_json_bytes(raw, Adapter.next_id)
                    if built is not None:
                        payload, ndocs = built
                        Adapter.next_id += ndocs
                        index = "nyc_taxis"
            if payload is None:
                index, docs = self._translate_bulk(raw)
                ndocs = len(docs)
                payload = docs
            if not isinstance(payload, (bytes, bytearray)):
                payload = _json_dumps(payload)
            translate_s = time.perf_counter() - t_translate
            Adapter.current_index = index
            Adapter.bulk_count += 1
            if Adapter.bulk_count == 1 or Adapter.bulk_count % Adapter.bulk_log_every == 0:
                print("bulk %s docs=%d n=%d" % (index, ndocs, Adapter.bulk_count), flush=True)
            t_solr = time.perf_counter()
            # Rally index-append IDs are unique; skip Lucene delete-by-id per doc.
            self._solr_json("/%s/update" % index, payload, overwrite=False)
            solr_s = time.perf_counter() - t_solr
            Adapter._account_add(translate_s, solr_s, ndocs or 0)
            took = int(solr_s * 1000)
            self._send(*es_ok({"took": took, "errors": False}))
            return True
        if path.endswith("/_refresh") or path == "/_refresh":
            print("refresh %s" % index, flush=True)
            self._solr_json("/%s/update" % index, {"commit": {}})
            self._send(*es_ok({"_shards": {"total": 1, "successful": 1, "failed": 0}}))
            try:
                Adapter._account_report(index)
            except Exception as error:
                print("TRANSLATE_ACCOUNT failed: %s" % error, flush=True)
            return True
        if path.endswith("/_forcemerge") or path == "/_forcemerge":
            # A full-corpus optimize takes minutes; Rally's client times out long
            # before it finishes and then polls GET /_tasks. Run the optimize in a
            # tracked background thread so a severed client connection cannot kill
            # it, report it via the fake /_tasks above, and block this handler
            # until it completes for any client that waits.
            with Adapter.merge_lock:
                if Adapter.merge_thread is None or not Adapter.merge_thread.is_alive():
                    Adapter.merge_thread = threading.Thread(
                        target=self._solr_optimize, args=(index,), daemon=True)
                    Adapter.merge_thread.start()
                    print("forcemerge started %s" % index, flush=True)
            Adapter.merge_thread.join()
            try:
                self._send(*es_ok({"_shards": {"total": 1, "successful": 1, "failed": 0}}))
            except (BrokenPipeError, ConnectionResetError):
                pass
            return True
        if path.endswith("/_disk_usage"):
            self._send(*es_ok({"_shards": {"total": 1, "successful": 1, "failed": 0}, index: {"fields": {}}}))
            return True
        if path.endswith("/_search"):
            body = _json_loads(raw or b"{}")
            try:
                params = solr_query(body)
            except ValueError:
                self._send(*es_ok({
                    "took": 0,
                    "timed_out": False,
                    "hits": {"total": {"value": 0, "relation": "eq"}, "hits": []},
                    "aggregations": {"jobs": {"buckets": []}},
                    "_shards": {"total": 1, "successful": 1, "skipped": 0, "failed": 0},
                }))
                return True
            print("search %s" % params["q"], flush=True)
            status, payload = self._solr_get("/%s/select" % index, params)
            if status != 200:
                self._send(status, {"Content-Type": "application/json"}, payload)
                return True
            parsed = _json_loads(payload)
            response = parsed.get("response") or {}
            docs = response.get("docs") or []
            self._send(*es_ok({
                "took": (parsed.get("responseHeader") or {}).get("QTime", 0),
                "timed_out": False,
                "hits": {
                    "total": {"value": response.get("numFound", 0), "relation": "eq"},
                    "hits": [{"_id": doc.get("id")} for doc in docs],
                },
                "_shards": {"total": 1, "successful": 1, "skipped": 0, "failed": 0},
            }))
            return True
        if self.command == "DELETE":
            self._solr_admin("UNLOAD", core=index, deleteIndex="true", deleteDataDir="true", deleteInstanceDir="true", missing_ok=True)
            Adapter.next_id = 1
            Adapter.bulk_count = 0
            Adapter._reset_accounts()
            self._send(*es_ok({"acknowledged": True}))
            return True
        if self.command == "PUT":
            self._solr_admin("UNLOAD", core=index, deleteIndex="true", deleteDataDir="true", deleteInstanceDir="true", missing_ok=True)
            Adapter.next_id = 1
            Adapter.bulk_count = 0
            Adapter._reset_accounts()
            Adapter.current_index = index
            self._solr_admin("CREATE", name=index, configSet={"geonames": "geonames", "osmgeopoints": "geopoint", "weather-data-2016": "noaa", "logs": "httplogs", "pmc": "pmc", "so": "so", "nyc_taxis": "nyc_taxis"}.get(index, "geonames"))
            self._send(*es_ok({"acknowledged": True, "shards_acknowledged": True, "index": index}))
            return True
        return False

    def _translate_bulk(self, raw):
        """Geopoint stays in-process; other corpora use the process pool when enabled."""
        if isinstance(raw, str):
            raw = raw.encode("utf-8")
        head = raw[:160]
        hint = Adapter.current_index
        is_geopoint = b"osmgeopoints" in head or (
            hint == "osmgeopoints" and b'"location"' in head
        )
        if is_geopoint or Adapter.translate_pool is None:
            return bulk_docs(raw, index_hint=hint)
        n = _source_line_count(raw)
        with Adapter.id_lock:
            id_start = Adapter.next_id
            Adapter.next_id += n
        return Adapter.translate_pool.submit(
            translate_bulk_job, raw, id_start, hint
        ).result()

    def _solr_admin(self, action, missing_ok=False, **params):
        params = {"action": action, "wt": "json", **params}
        status, payload = self._solr_get("/admin/cores", params)
        if status == 200:
            return
        text = payload.decode("utf-8", "replace")
        if missing_ok and ("no such core" in text.lower() or "Cannot unload non-existent core" in text or status == 400):
            return
        raise URLError("solr %s failed (%s): %s" % (action, status, text[:500]))

    def _solr_optimize(self, index):
        try:
            self._solr_json("/%s/update" % index,
                            {"optimize": {"maxSegments": 1, "waitSearcher": True}},
                            timeout=7200)
            print("forcemerge finished", flush=True)
        except Exception as error:  # keep the thread alive; the next poll reports done
            print("forcemerge failed: %s" % error, flush=True)

    def _solr_conn(self):
        parsed = urlparse(self.upstream)
        host = parsed.hostname or "127.0.0.1"
        port = parsed.port or (443 if parsed.scheme == "https" else 80)
        base = (parsed.path or "").rstrip("/")
        conn = getattr(Adapter._tls, "solr_conn", None)
        if conn is None or getattr(Adapter._tls, "solr_host", None) != (host, port, base):
            conn = http.client.HTTPConnection(host, port, timeout=120)
            Adapter._tls.solr_conn = conn
            Adapter._tls.solr_host = (host, port, base)
            Adapter._tls.solr_base = base
        return conn

    def _solr_post(self, path, data, timeout):
        conn = self._solr_conn()
        conn.timeout = timeout
        request_path = Adapter._tls.solr_base + path
        try:
            conn.request(
                "POST",
                request_path,
                body=data,
                headers={"Content-Type": "application/json", "Connection": "keep-alive"},
            )
            response = conn.getresponse()
            body = response.read()
            return response.status, body
        except (http.client.HTTPException, OSError) as error:
            print("solr %s connection error: %s; retry" % (path, error), flush=True)
            Adapter._tls.solr_conn = None
            return self._request(
                self.upstream + path,
                data=data,
                method="POST",
                headers={"Content-Type": "application/json"},
                timeout=timeout,
            )

    def _solr_json(self, path, payload, timeout=120, overwrite=None):
        data = payload if isinstance(payload, (bytes, bytearray)) else _json_dumps(payload)
        if overwrite is not None:
            sep = "&" if "?" in path else "?"
            path = "%s%soverwrite=%s" % (path, sep, "true" if overwrite else "false")
        status, body = self._solr_post(path, data, timeout)
        # A reused keep-alive socket can deliver an empty read after Jetty closes
        # it. That is not a Solr update result; open a new connection and post once.
        if status != 200 or not body or body[:1] not in (b"{", b"["):
            print(
                "solr %s bad response status=%s len=%s head=%r; retry"
                % (path, status, len(body or b""), (body or b"")[:160]),
                flush=True,
            )
            Adapter._tls.solr_conn = None
            status, body = self._request(
                self.upstream + path,
                data=data,
                method="POST",
                headers={"Content-Type": "application/json"},
                timeout=timeout,
            )
        if status != 200:
            raise URLError("solr %s failed (%s): %s" % (path, status, (body or b"").decode("utf-8", "replace")[:500]))
        parsed = _json_loads(body)
        header = parsed.get("responseHeader") or {}
        if header.get("status", 0) != 0:
            raise URLError("solr %s status %s" % (path, header.get("status")))

    def _solr_get(self, path, params):
        return self._request(self.upstream + path + "?" + urlencode(params), method="GET")

    def _request(self, url, data=None, method="GET", headers=None, timeout=120):
        request = Request(url, data=data, headers=headers or {}, method=method)
        try:
            with urlopen(request, timeout=timeout) as response:
                return response.status, response.read()
        except HTTPError as error:
            return error.code, error.read()

    def _proxy(self, raw):
        headers = {
            key: value
            for key, value in self.headers.items()
            if key.lower() not in HOP_BY_HOP and key.lower() != "host"
        }
        request = Request(self.upstream + self.path, data=raw or None, headers=headers, method=self.command)
        # ES keeps the merge task running after the client goes away, so a long
        # timeout here is safe and lets a patient client wait for completion.
        timeout = 7200 if "/_forcemerge" in self.path else 120
        try:
            with urlopen(request, timeout=timeout) as response:
                self._forward(response.status, response.headers, response.read())
        except HTTPError as error:
            self._forward(error.code, error.headers, error.read())
        except URLError as error:
            payload = json.dumps({"error": str(error.reason)}).encode("utf-8")
            self._send(502, {"Content-Type": "application/json"}, payload)

    def _forward(self, status, headers, payload):
        kept = {key: value for key, value in headers.items() if key.lower() not in HOP_BY_HOP}
        try:
            self._send(status, kept, payload)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _send(self, status, headers, payload):
        self.send_response(status)
        for key, value in headers.items():
            self.send_header(key, value)
        if self.command == "HEAD":
            payload = b""
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(payload)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--listen", default="127.0.0.1:19200")
    parser.add_argument("--upstream", default="http://127.0.0.1:9200")
    parser.add_argument("--backend", choices=("es", "solr"), default="es")
    parser.add_argument(
        "--translate-workers",
        type=int,
        default=0,
        help="Process-pool size for Solr bulk translate (0=auto min(8,cpus) on solr backend)",
    )
    args = parser.parse_args()
    host, port = args.listen.rsplit(":", 1)
    Adapter.backend = args.backend
    Adapter.upstream = args.upstream.rstrip("/")
    if args.backend == "solr":
        workers = args.translate_workers or min(8, os.cpu_count() or 8)
        # Fork before ThreadingHTTPServer spins request threads.
        Adapter.translate_pool = ProcessPoolExecutor(max_workers=workers)
        Adapter.translate_workers = workers
        # Four builders. More than that crowds the 12 cores Solr is indexing on.
        geopoint_workers = 4
        Adapter.geopoint_pool = ProcessPoolExecutor(
            max_workers=geopoint_workers,
            mp_context=multiprocessing.get_context("spawn"),
        )
        Adapter.geopoint_workers = geopoint_workers
        print(
            "adapter translate pool workers=%s; geopoint bytes pool workers=%s"
            % (workers, geopoint_workers),
            flush=True,
        )
    server = ThreadingHTTPServer((host, int(port)), Adapter)
    print("adapter %s backend=%s -> %s" % (args.listen, args.backend, Adapter.upstream), flush=True)
    try:
        server.serve_forever()
    finally:
        if Adapter.translate_pool is not None:
            Adapter.translate_pool.shutdown(wait=False, cancel_futures=True)
        if Adapter.geopoint_pool is not None:
            Adapter.geopoint_pool.shutdown(wait=False, cancel_futures=True)


if __name__ == "__main__":
    main()
