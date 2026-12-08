// Copyright 2026 Ishan Chattopadhyaya and luxir-lucene contributors
// SPDX-License-Identifier: Apache-2.0

/*
 * lxl.cpp - see lxl.h.
 *
 * Writing drives Luxir's PostingsWriter/TextWriter directly (the same calls
 * FullTextHandler::flushPositions makes) into a RAMDir. Reading opens a
 * PostingsReader over caller-owned regions through a read-only Directory,
 * and query execution wraps that PostingsReader in a one-segment IndexReader
 * so Luxir's own weights, bulk scorers and collectors run unchanged.
 *
 * Copyright 2026 luxir-lucene contributors. Apache-2.0.
 */
#include "lxl.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <numeric>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <memory_resource>
#include <optional>
#include <span>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <boost/unordered/unordered_flat_map.hpp>

#include "luxir/analysis/Analyzer.h"
#include "luxir/api/luxir_index.hpp"
#include "luxir/api/luxir_types.hpp"
#include "luxir/index/ColumnIndexing.h"
#include "luxir/index/CommitSnapshot.h"
#include "luxir/index/IntColWriter.h"
#include "luxir/index/Inverter.h"
#include "luxir/index/NormsWriter.h"
#include "luxir/index/PointsWriter.h"
#include "luxir/index/PostingsWriter.h"
#include "luxir/index/StoredFieldsWriter.h"
#include "luxir/query/AllQuery.h"
#include "luxir/query/AutomatonQuery.h"
#include "luxir/query/BooleanQuery.h"
#include "luxir/query/BoostQuery.h"
#include "luxir/query/ConstantScoreQuery.h"
#include "luxir/query/DisMaxQuery.h"
#include "luxir/query/MatchNoDocsQuery.h"
#include "luxir/query/NumericPredicateQuery.h"
#include "luxir/query/PhraseQuery.h"
#include "luxir/query/PointsMaterialize.h"
#include "luxir/query/QueryPrep.h"
#include "luxir/query/PrefixQuery.h"
#include "luxir/query/Query.h"
#include "luxir/query/TermInSetQuery.h"
#include "luxir/query/TermQuery.h"
#include "luxir/reader/CatalogRange.h"
#include "luxir/store/IndexFormat.h"
#include "luxir/reader/DfaIntersectEnum.h"
#include "luxir/reader/DocsEnum.h"
#include "luxir/reader/IntColReader.h"
#include "luxir/reader/NormsReader.h"
#include "luxir/reader/PointsReader.h"
#include "luxir/reader/PosEnum.h"
#include "luxir/reader/PostingsReader.h"
#include "luxir/reader/SegmentCore.h"
#include "luxir/reader/StoredFieldsReader.h"
#include "luxir/reader/TermsEnum.h"
#include "luxir/schema/FieldType.h"
#include "luxir/schema/Schema.h"
#include "luxir/schema/SchemaBinding.h"
#include "luxir/search/Collector.h"
#include "luxir/search/DocSet.h"
#include "luxir/search/IndexReader.h"
#include "luxir/store/Directory.h"
#include "luxir/util/automaton/ByteDfa.h"

using namespace luxir;

namespace {

thread_local std::string lastError;

int32_t fail(const char* what) {
  lastError = what;
  return -1;
}

template <typename F>
int32_t guarded(F&& f) {
  try {
    return f();
  } catch (const std::exception& e) {
    return fail(e.what());
  } catch (...) {
    return fail("unknown native exception");
  }
}

template <typename T, typename F>
T* guardedPtr(F&& f) {
  try {
    return f();
  } catch (const std::exception& e) {
    fail(e.what());
  } catch (...) {
    fail("unknown native exception");
  }
  return nullptr;
}

// ---- read-only directory over caller-owned regions ---------------------------------

class RegionFile final : public InputFile {
  const char* start;
  size_t len;

public:
  RegionFile(const char* start, size_t len) : start(start), len(len) {}
  size_t size() override { return len; }
  bool holdsFree() const override { return true; }
  HeldRange acquire(ByteRange range) override {
    if (range.offset > len || range.length > len - range.offset) {
      throw std::out_of_range("lxl: region read past end");
    }
    return {start + range.offset, range.length};
  }
};

// Caller-owned segment bytes, plus any schema file published into the directory.
class RegionDir final : public Directory {
  struct Entry {
    std::shared_ptr<InputFile> file;
    std::unique_ptr<char[]> owned;
    std::string version;
  };
  std::map<std::string, Entry, std::less<>> files;
  uint64_t nextVersion = 0;

  [[noreturn]] static void readOnly() { throw std::logic_error("lxl: read-only directory"); }

public:
  void add(std::string name, const char* data, size_t len) {
    files.insert_or_assign(std::move(name), Entry{std::make_shared<RegionFile>(data, len), nullptr, {}});
  }
  void listFiles(std::vector<FileInfo>& target) override {
    for (auto& [name, e] : files) target.push_back({name, (uint64_t)e.file->size()});
  }
  std::shared_ptr<InputFile> openFile(std::string_view name, OpenOptions) override {
    auto it = files.find(name);
    return it == files.end() ? nullptr : it->second.file;
  }
  std::shared_ptr<ChecksumReader> openChecksum(std::string_view name, bool) override {
    auto file = openFile(name, {});
    if (!file) return nullptr;
    class RegionChecksumReader final : public ChecksumReader {
      std::shared_ptr<InputFile> file;

    public:
      explicit RegionChecksumReader(std::shared_ptr<InputFile> file) : file(std::move(file)) {}
      uint64_t size() const override { return file->size(); }
      std::shared_ptr<InputFile> map() override { return file; }
      FileCheck checksum(const std::function<void(size_t)>& progress) override {
        auto hold = file->acquire({0, file->size()});
        auto data = hold.bytes();
        if (progress) progress(data.size());
        return {(uint64_t)data.size(), XXH3_64bits(data.data(), data.size())};
      }
    };
    return std::make_shared<RegionChecksumReader>(std::move(file));
  }
  std::unique_ptr<File> createFile(const std::string_view) override { readOnly(); }
  bool deleteFile(const std::string_view name) override { return files.erase(std::string(name)) != 0; }
  void deleteDurably(std::span<const std::string> names) override {
    for (const auto& name : names) files.erase(name);
  }
  void finishFile(File&) override { readOnly(); }
  std::optional<PublicationVersion> publishFile(std::string_view name, std::span<const std::byte> bytes,
                                                PublishCondition condition) override {
    if (condition.mode == PublishMode::CREATE_ONLY && files.contains(name)) return {};
    auto owned = std::make_unique<char[]>(bytes.size());
    if (!bytes.empty()) std::memcpy(owned.get(), bytes.data(), bytes.size());
    auto file = std::make_shared<RegionFile>(owned.get(), bytes.size());
    auto version = std::to_string(++nextVersion);
    files.insert_or_assign(std::string(name), Entry{std::move(file), std::move(owned), version});
    return version;
  }
  std::optional<Publication> readPublished(std::string_view name) override {
    auto it = files.find(name);
    if (it == files.end()) return {};
    auto hold = it->second.file->acquire({0, it->second.file->size()});
    auto data = hold.bytes();
    return Publication{std::string(data.data(), data.size()), it->second.version};
  }
  void sync(std::span<const std::string>) override {}
  void clear() override { files.clear(); }
  void linkFile(Directory&, std::string_view) override { readOnly(); }
};

constexpr uint64_t SEG_ID = 0;
constexpr uint64_t CREATOR_EPOCH = 0;

// The name Luxir's schema indexes a native text field under, as LuxirTextField.schemaName (Java)
// maps it: itself when Luxir can hold it (ASCII letters first, then letters, digits and single
// underscores, at most 127), else "lx" + its UTF-8 bytes in hex.
std::string schemaName(std::string_view field) {
  bool native = !field.empty() && field.size() <= 127 && !field.contains("__");
  for (size_t i = 0; native && i < field.size(); i++) {
    char c = field[i];
    bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    native = letter || (i > 0 && ((c >= '0' && c <= '9') || c == '_'));
  }
  if (native) return std::string(field);
  static constexpr char HEX[] = "0123456789abcdef";
  std::string name = "lx";
  for (unsigned char b : field) {
    name += HEX[b >> 4];
    name += HEX[b & 15];
  }
  return name;
}

// A field's header in `pr` (decoded once and kept by the reader), or none. Fields are found by
// their own name, else (native text fields) by their schema name.
const DecodedFieldRecord* findField(PostingsReader& pr, std::string_view name) {
  const DecodedFieldRecord* field = pr.fieldInfo(name);
  if (field == nullptr) {
    std::string indexed = schemaName(name);
    if (indexed != name) field = pr.fieldInfo(indexed);
  }
  return field;
}

}  // namespace

// ---- writer ---------------------------------------------------------------------------

// Values of one native string field, buffered while documents are indexed: each distinct
// term once (in blocks), and per value its doc and term id. At flush it yields both the
// doc-values ordinal column with its dictionary and the docs-only postings.
struct StrBuf {
  std::string name;
  boost::unordered_flat_map<std::string_view, int32_t> ids;
  std::vector<std::unique_ptr<char[]>> blocks;
  size_t blockUsed = 0, blockCap = 0, termBytes = 0;
  std::vector<std::string_view> terms;  // by id
  std::vector<int32_t> docs, vals;      // per value, in doc order
  std::vector<int32_t> rank;            // id -> sorted rank (after sort())
  std::vector<int32_t> byRank;          // sorted rank -> id

  void add(int32_t doc, std::string_view term) {
    if (!docs.empty() && doc < docs.back()) throw std::invalid_argument("lxl: string values out of doc order");
    auto it = ids.find(term);
    int32_t id;
    if (it != ids.end()) {
      id = it->second;
    } else {
      if (blocks.empty() || blockUsed + term.size() > blockCap) {
        blockCap = std::max<size_t>(64 << 10, term.size());
        blocks.push_back(std::make_unique<char[]>(blockCap));
        blockUsed = 0;
      }
      char* dst = blocks.back().get() + blockUsed;
      if (!term.empty()) std::memcpy(dst, term.data(), term.size());
      blockUsed += term.size();
      termBytes += term.size();
      std::string_view stored(dst, term.size());
      id = (int32_t)terms.size();
      terms.push_back(stored);
      ids.emplace(stored, id);
      rank.clear();  // a new term invalidates any earlier sort
    }
    docs.push_back(doc);
    vals.push_back(id);
  }

  void sort() {
    if (rank.size() == terms.size()) return;
    byRank.resize(terms.size());
    std::iota(byRank.begin(), byRank.end(), 0);
    // std::string_view compares as unsigned bytes: Lucene's BytesRef order
    std::sort(byRank.begin(), byRank.end(), [&](int32_t a, int32_t b) { return terms[(size_t)a] < terms[(size_t)b]; });
    rank.assign(terms.size(), 0);
    for (size_t r = 0; r < byRank.size(); r++) rank[(size_t)byRank[r]] = (int32_t)r;
  }

  int64_t ram() const {
    return (int64_t)(blocks.size() * blockCap + ids.bucket_count() * (sizeof(std::string_view) + sizeof(int32_t) + 1) +
                     terms.capacity() * sizeof(std::string_view) + (docs.capacity() + vals.capacity()) * 4 +
                     (rank.capacity() + byRank.capacity()) * 4);
  }
};

// Every Luxir segment records its documents' request (birth) versions, which order Luxir's own
// deletes against adds. Lucene applies deletes here, so all of a segment's documents share one.
constexpr uint64_t BIRTH_VERSION = 1;

struct lxl_writer {
  RAMDir dir;
  std::unique_ptr<PostingsWriter> ownPw;  // plain mode: Lucene inverts, we encode
  std::unique_ptr<Inverter> inverter;     // inverter mode: Luxir analyzes and inverts
  PostingsWriter* pw = nullptr;
  std::vector<Inverter::InputHandler*> handlers;  // by field ordinal (inverter mode)
  std::shared_ptr<PostingsReader> finished;       // the written segment, for statistics
  MemPool pool;
  PostingsWriter::IndexFieldInfo* fi = nullptr;
  std::unique_ptr<TextWriter> tw;
  NormsWriter::PreparedNorms prepared;
  std::vector<int32_t> normDocs;
  // current term, kept for endTerm
  std::string term;
  std::array<char, PackedTerm::MAX_BYTES> packed;
  bool inTerm = false;
  // stored values (store mode), field ids rendered as names
  std::unique_ptr<StoredFieldsWriter> stored;
  std::deque<std::string> storedNames;  // deque: names are referenced while it grows
  // native string fields (inverter mode), by ordinal
  std::vector<std::unique_ptr<StrBuf>> strs;
  // finished output
  std::vector<std::string> names;
  std::vector<std::shared_ptr<InputFile>> files;

  explicit lxl_writer(int32_t maxDoc) {
    ownPw = std::make_unique<PostingsWriter>(dir, SEG_ID, CREATOR_EPOCH, maxDoc);
    pw = ownPw.get();
  }

  explicit lxl_writer(std::shared_ptr<Schema> schema) {
    inverter = std::make_unique<Inverter>(dir, SEG_ID, CREATOR_EPOCH, std::move(schema));
    inverter->updateVersions(BIRTH_VERSION);
    pw = &inverter->getPostingsWriter();
  }
};

namespace {

// A term for TextWriter::startTerm/endTerm, which copy what they keep: packed into the caller's
// buffer, not the writer's pool (a pool copy per call takes the writer's lock and is never freed).
PackedTerm packTerm(std::array<char, PackedTerm::MAX_BYTES>& buf, std::string_view term) {
  assert(term.size() <= PackedTerm::MAX_LEN);
  std::memcpy(buf.data() + 1, term.data(), term.size());
  return PackedTerm(buf.data(), (uint32_t)term.size());
}

// NormsWriter::prepare/writeValues, fed from arrays instead of indexing streams.
void prepareNorms(lxl_writer& w, const int32_t* docs, const uint8_t* values, int32_t n) {
  auto& prepared = w.prepared;
  int32_t maxDoc = w.pw->getMaxDoc(SpaceOrdinal::ROOT);
  prepared = {};
  prepared.presence = {n, {}};
  prepared.maxDoc = maxDoc;
  w.normDocs.assign(docs, docs + n);
  if (n == 0) return;
  prepared.flat = useDocIdIndexing(n, maxDoc);
  auto* bytes = (uint8_t*)w.pool.alloc((size_t)n);
  std::memcpy(bytes, values, (size_t)n);
  prepared.ordinalNorms = {bytes, (size_t)n};
  if (n < maxDoc) {
    RAMFile tempFile("norm-docs");
    OutputStream tempOut(&tempFile);
    MemPool scratch;
    DocsWriter dw(scratch, tempOut);
    for (int32_t i = 0; i < n; i++) dw.addDoc(docs[i]);
    dw.finish();
    tempOut.close();
    size_t bitsetLen = tempFile.size();
    char* bitsetBytes = w.pool.alloc(bitsetLen, screaming::BitSet::BLOCK_ALIGN);
    tempFile.copyTo(bitsetBytes);
    prepared.docsBitset.set(bitsetBytes + bitsetLen);

    auto outPtr = w.pw->getOutputStream();
    OutputStream& out = *outPtr;
    static constexpr char zeros[screaming::BitSet::BLOCK_ALIGN] = {};
    size_t pad = (screaming::BitSet::BLOCK_ALIGN - (out.size() & (screaming::BitSet::BLOCK_ALIGN - 1)))
                 & (screaming::BitSet::BLOCK_ALIGN - 1);
    if (pad > 0) out.write(zeros, pad);
    auto start = outPtr.pos();
    out.write(bitsetBytes, bitsetLen);
    auto slice = w.pw->finishStream(std::move(outPtr));
    prepared.presence = {n, slice.subSlice(start, bitsetLen)};
  }
}

std::optional<field_parts::Norms> writeNorms(lxl_writer& w) {
  auto& prepared = w.prepared;
  int32_t maxDoc = prepared.maxDoc;
  int32_t n = prepared.presence.docsWithField;
  if (n == 0) return {};
  auto outPtr = w.pw->getOutputStream();
  OutputStream& out = *outPtr;
  if (prepared.flat) {
    if (!prepared.presence.bitmap) {
      out.write((const char*)prepared.ordinalNorms.data(), (size_t)maxDoc);
    } else {
      static const char zeroes[4096] = {};
      auto zero = [&](int64_t len) {
        while (len > 0) {
          int64_t chunk = std::min<int64_t>(len, (int64_t)sizeof(zeroes));
          out.write(zeroes, (size_t)chunk);
          len -= chunk;
        }
      };
      int32_t next = 0;
      for (int32_t i = 0; i < n; i++) {
        int32_t doc = w.normDocs[(size_t)i];
        zero((int64_t)doc - next);
        out.write((char)prepared.ordinalNorms[(size_t)i]);
        next = doc + 1;
      }
      zero((int64_t)maxDoc - next);
    }
  } else {
    out.write((const char*)prepared.ordinalNorms.data(), (size_t)n);
  }
  auto mode = prepared.flat ? field_parts::NormsMode::FLAT : field_parts::NormsMode::SPARSE;
  auto slice = w.pw->finishStream(std::move(outPtr));
  return field_parts::Norms{slice.location, mode};
}

}  // namespace

extern "C" {

int32_t lxl_abi_version(void) { return LXL_ABI_VERSION; }

const char* lxl_last_error(void) { return lastError.c_str(); }

lxl_writer* lxl_writer_new(int32_t max_doc) {
  return guardedPtr<lxl_writer>([&] { return new lxl_writer(max_doc); });
}

int32_t lxl_writer_start_field(lxl_writer* w, const char* name, int32_t name_len,
                               const int32_t* norm_docs, const uint8_t* norm_values,
                               int32_t num_norms) {
  return guarded([&] {
    if (w->tw) return fail("lxl: previous field not ended");
    // under the name native flush indexes text with, so every segment agrees (see schemaName)
    auto& fi = w->pw->addField(SpaceOrdinal::ROOT, schemaName(std::string_view(name, (size_t)name_len)));
    fi.header.type = FieldType::TEXT;
    fi.header.flags = FieldType::INDEX_DOCS_FREQS_POSITIONS;
    w->fi = &fi;
    prepareNorms(*w, norm_docs, norm_values, num_norms);
    w->tw = std::make_unique<TextWriter>(*w->pw);
    w->tw->startField(SpaceOrdinal::ROOT, fi);
    w->tw->setNorms(w->prepared.textView());
    return 0;
  });
}

int32_t lxl_writer_term(lxl_writer* w, const uint8_t* term, int32_t term_len,
                        const int32_t* docs, const int32_t* freqs, int32_t num_docs,
                        const int32_t* positions, int32_t flags) {
  return guarded([&] {
    if (!w->tw) return fail("lxl: no field started");
    if (term_len > LXL_MAX_TERM) return fail("lxl: term longer than 255 bytes");
    TextWriter& tw = *w->tw;
    if (flags & LXL_TERM_START) {
      if (w->inTerm) return fail("lxl: term not ended");
      w->term.assign((const char*)term, (size_t)term_len);
      tw.startTerm(packTerm(w->packed, w->term));
      w->inTerm = true;
    }
    if (!w->inTerm) return fail("lxl: term not started");
    const int32_t* pos = positions;
    for (int32_t i = 0; i < num_docs; i++) {
      int32_t doc = docs[i];
      tw.startDoc(doc);
      // Luxir stores strictly increasing positions; a repeated position (the
      // same term stacked at one position) is kept once.
      int32_t prev = -1;
      for (int32_t j = 0; j < freqs[i]; j++) {
        int32_t p = pos[j];
        if (p > prev) {
          tw.addPositionDelta(p - prev);
          prev = p;
        }
      }
      pos += freqs[i];
      tw.endDoc(doc);
    }
    if (flags & LXL_TERM_END) {
      tw.endTerm(packTerm(w->packed, w->term));
      w->inTerm = false;
    }
    return 0;
  });
}

int32_t lxl_writer_end_field(lxl_writer* w) {
  return guarded([&] {
    if (!w->tw) return fail("lxl: no field started");
    if (w->inTerm) return fail("lxl: term not ended");
    auto terms = w->tw->endField();
    w->tw.reset();
    if (w->prepared.presence.docsWithField > 0) {
      w->fi->setPostings(std::move(terms));
      w->fi->setPresence(w->prepared.presence);
      if (auto norms = writeNorms(*w)) w->fi->setNorms(*norms);
    }
    w->fi = nullptr;
    return 0;
  });
}

int32_t lxl_writer_finish(lxl_writer* w) {
  return guarded([&] {
    if (w->tw) return fail("lxl: field not ended");
    w->names.clear();
    if (w->inverter) {
      w->inverter->flush(&w->names);
    } else {
      if (w->stored) {
        if (auto stored = w->stored->finish(w->pw->getMaxDoc(SpaceOrdinal::ROOT))) {
          w->pw->addStoredField(SpaceOrdinal::ROOT, Postings::STORED_DEFAULT_RESOURCE,
                                w->pw->getMaxDoc(SpaceOrdinal::ROOT), *stored);
        }
      }
      VersionRunBuilder births;
      births.add(0, BIRTH_VERSION);
      w->pw->writeVersionRuns(births);
      w->pw->finish(&w->names);
    }
    // Luxir writes a segment for any documents, even with no fields; the codec reads no files as
    // "nothing stored here", so a segment without fields is dropped.
    if (!w->names.empty()) {
      auto core = SegmentCore::create(w->dir, SEG_ID, CREATOR_EPOCH);
      if (core) w->finished = std::shared_ptr<PostingsReader>(core, &core->rootReader());
      if (!w->finished || w->finished->numFields() == 0) {
        w->finished.reset();
        w->names.clear();
      }
    }
    for (auto& name : w->names) {
      auto f = w->dir.openFile(name);
      if (!f) return fail("lxl: finished file missing");
      w->files.push_back(std::move(f));
    }
    return (int32_t)w->names.size();
  });
}

int32_t lxl_writer_file(lxl_writer* w, int32_t i, const char** name, const uint8_t** data,
                        int64_t* len) {
  if (i < 0 || (size_t)i >= w->files.size()) return fail("lxl: file index out of range");
  auto hold = w->files[(size_t)i]->acquire({0, w->files[(size_t)i]->size()});
  auto bytes = hold.bytes();
  *name = w->names[(size_t)i].c_str();
  *data = (const uint8_t*)bytes.data();
  *len = (int64_t)bytes.size();
  return 0;
}

void lxl_writer_free(lxl_writer* w) { delete w; }

lxl_writer* lxl_writer_new_inverter(const char* schema_json, int32_t len) {
  return guardedPtr<lxl_writer>([&] {
    std::pmr::monotonic_buffer_resource arena;
    api::SchemaDef def;
    if (!api::read_json(def, std::string_view(schema_json, (size_t)len), arena)) {
      throw std::invalid_argument("lxl: invalid schema JSON");
    }
    return new lxl_writer(Schema::fromProto(def));
  });
}

int32_t lxl_writer_field_ord(lxl_writer* w, const char* name, int32_t len) {
  return guarded([&] {
    if (!w->inverter) return fail("lxl: not an inverter writer");
    auto& handler = w->inverter->getIndexHandler(std::string_view(name, (size_t)len));
    for (size_t i = 0; i < w->handlers.size(); i++) {
      if (w->handlers[i] == &handler) return (int32_t)i;
    }
    w->handlers.push_back(&handler);
    return (int32_t)w->handlers.size() - 1;
  });
}

int32_t lxl_writer_add_docs(lxl_writer* w, int32_t n, const int32_t* docs, const int32_t* ords,
                            const uint8_t* text, const int64_t* offsets) {
  return guarded([&] {
    if (!w->inverter) return fail("lxl: not an inverter writer");
    Inverter& inv = *w->inverter;
    std::vector<std::string_view> values;
    std::vector<int32_t> order;
    int32_t i = 0;
    while (i < n) {
      int32_t doc = docs[i];
      if (doc < inv.getMaxDoc()) return fail("lxl: documents out of order");
      while (inv.getMaxDoc() < doc) {  // docs without Luxir text
        inv.startDoc();
        inv.finishDoc();
      }
      inv.startDoc();
      int32_t end = i;
      while (end < n && docs[end] == doc) end++;
      // A field's values need not be adjacent (Solr's copyField puts each copy right after its
      // source): group them by field, in order, so each field is indexed once per doc.
      order.clear();
      for (int32_t k = i; k < end; k++) order.push_back(k);
      std::stable_sort(order.begin(), order.end(), [&](int32_t a, int32_t b) { return ords[a] < ords[b]; });
      for (size_t g = 0; g < order.size();) {
        int32_t ord = ords[order[g]];
        if (ord < 0 || (size_t)ord >= w->handlers.size()) return fail("lxl: bad field ordinal");
        values.clear();
        size_t h = g;
        for (; h < order.size() && ords[order[h]] == ord; h++) {
          int32_t k = order[h];
          values.emplace_back((const char*)text + offsets[k], (size_t)(offsets[k + 1] - offsets[k]));
        }
        w->handlers[(size_t)ord]->index(inv, std::span<const std::string_view>(values.data(), values.size()));
        g = h;
      }
      inv.finishDoc();
      i = end;
    }
    return 0;
  });
}

int64_t lxl_writer_ram(lxl_writer* w) {
  if (w->inverter) {
    int64_t ram = (int64_t)w->inverter->memSize();
    for (auto& sb : w->strs) ram += sb->ram();
    return ram;
  }
  // the chunks compressed so far (charged to the RAM directory as its buffers grow) and at most a
  // chunk pending
  return w->stored ? (int64_t)w->dir.storageBytes() + (int64_t)w->stored->format().chunkTarget : 0;
}

int32_t lxl_writer_set_max_doc(lxl_writer* w, int32_t max_doc) {
  return guarded([&] {
    if (w->inverter) {
      Inverter& inv = *w->inverter;
      if (inv.getMaxDoc() > max_doc) return fail("lxl: more documents than the segment");
      while (inv.getMaxDoc() < max_doc) {
        inv.startDoc();
        inv.finishDoc();
      }
    }
    w->pw->setMaxDoc(max_doc);
    return 0;
  });
}

int32_t lxl_writer_field_stats(lxl_writer* w, const char* name, int32_t len, int64_t* stats) {
  return guarded([&] {
    if (w->files.empty()) return fail("lxl: writer not finished");
    if (!w->finished) {
      auto core = SegmentCore::create(w->dir, SEG_ID, CREATOR_EPOCH);
      if (!core) return fail("lxl: segment files missing");
      w->finished = std::shared_ptr<PostingsReader>(core, &core->rootReader());
    }
    auto found = findField(*w->finished, std::string_view(name, (size_t)len));
    if (!found) return 0;
    const auto& totals = found->indexedTotals();
    stats[0] = totals.numTerms;
    stats[1] = found->docsWithField;
    stats[2] = totals.sumDocFreq;
    stats[3] = totals.sumTotalTermFreq;
    if (found->norms()) {
      // Lucene's docCount: docs with a term. The inverter counts every doc given the field, text
      // without tokens too, whose norm is 0.
      NormsReader norms(*w->finished, *found);
      int64_t withTokens = 0;
      if (const uint8_t* flat = norms.flatBase()) {
        for (int32_t d = 0; d < w->finished->maxDoc(); d++) withTokens += flat[d] != 0;
      } else {
        NormsReader::Iterator it(norms);
        for (int32_t d = it.next(); d != NormsReader::ENDDOC; d = it.next()) withTokens += it.value() != 0;
      }
      stats[1] = withTokens;
    }
    return 1;
  });
}

}  // extern "C"

// ---- reader ----------------------------------------------------------------------------

// A Luxir reader over segments we opened ourselves: a manifest naming them (no files, so
// nothing is opened or verified) plus the open readers it shares.
struct ListedFile {
  std::string name;
  uint64_t size = 0;
  uint64_t xxh3 = 0;
};

std::vector<ListedFile> listHashedFiles(Directory& dir) {
  std::vector<Directory::FileInfo> infos;
  dir.listFiles(infos);
  std::vector<ListedFile> out;
  out.reserve(infos.size());
  for (const auto& info : infos) {
    auto file = dir.openFile(info.name);
    if (!file) continue;
    auto hold = file->acquire({0, file->size()});
    auto body = hold.bytes();
    out.push_back({info.name, (uint64_t)body.size(), XXH3_64bits(body.data(), body.size())});
  }
  return out;
}

api::CatalogRange hashedCatalog(SegmentCore& core) {
  auto range = core.catalogRange();
  if (range.xxh3) return catalogRangeToManifest(range);
  auto bytes = core.slice({{Postings::PRIMARY_FILE, range.offset}, range.length}, ReadClass::METADATA);
  return {range.offset, range.length, XXH3_64bits(bytes.data(), bytes.size())};
}

// Opens an IndexReader over cores whose files already live in `dir` under their own segment names.
// The schema carries no fields: each field's type is what its segment persisted. Luxir's default
// schema would type fields by name ("*_s" a string, "*_i" an int), which a Solr schema need not follow.
std::shared_ptr<IndexReader> openIndex(Directory& dir, const std::vector<std::shared_ptr<SegmentCore>>& cores) {
  static const std::shared_ptr<Schema> schema = [] {
    auto s = Schema::fromProto(api::SchemaDef{});
    s->binding.version.local = 1;
    s->binding.version.epoch = 1;
    return s;
  }();
  static const std::string schemaFile = SchemaBinding::fileName(schema->binding.version);
  static const std::string incarnation = "lxl";
  auto listed = listHashedFiles(dir);
  std::vector<api::SegmentInfo> segs(cores.size());
  std::vector<std::vector<api::FileDescriptor>> files(cores.size());
  for (size_t i = 0; i < cores.size(); i++) {
    auto& core = *cores[i];
    auto prefix = Postings::getIndexFileNamePrefix(core.id(), core.epoch());
    for (const auto& file : listed) {
      if (file.name.starts_with(prefix)) files[i].push_back({file.name, file.size, file.xxh3});
    }
    segs[i].catalog = hashedCatalog(core);
    segs[i].creator_epoch = core.epoch();
    segs[i].seg_id = core.id();
    segs[i].max_doc = core.rootReader().maxDoc();
    segs[i].live_docs = segs[i].max_doc;
    segs[i].files = files[i];
  }
  api::IndexInfo info;
  info.version = IndexFormat::VERSION;
  info.schema = schema->binding.wire();
  info.schema_file = {schemaFile, 0, 0};
  info.incarnation = incarnation;
  info.segments = segs;
  auto bytes = std::make_shared<std::vector<std::byte>>();
  if (!api::encode(info, *bytes)) throw std::runtime_error("lxl: manifest encode failed");
  CommitSnapshot snapshot{};
  snapshot.bytes = std::move(bytes);
  snapshot.schema = schema;
  return std::make_shared<IndexReader>(dir, snapshot);
}

struct lxl_reader {
  RegionDir dir;
  std::shared_ptr<SegmentCore> core;
  std::shared_ptr<PostingsReader> postings;  // aliases core
  std::shared_ptr<IndexReader> index;        // one-segment view for query execution
};

extern "C" {

lxl_reader* lxl_reader_open(int32_t num_files, const char* const* names,
                            const uint8_t* const* data, const int64_t* lens) {
  return guardedPtr<lxl_reader>([&] {
    auto r = std::make_unique<lxl_reader>();
    for (int32_t i = 0; i < num_files; i++) {
      if (((uintptr_t)data[i] & 7) != 0) throw std::invalid_argument("lxl: region not 8-byte aligned");
      r->dir.add(names[i], (const char*)data[i], (size_t)lens[i]);
    }
    r->core = SegmentCore::create(r->dir, SEG_ID, CREATOR_EPOCH);
    if (!r->core) throw std::runtime_error("lxl: segment files missing");
    r->postings = std::shared_ptr<PostingsReader>(r->core, &r->core->rootReader());
    r->index = openIndex(r->dir, {r->core});
    return r.release();
  });
}

void lxl_reader_free(lxl_reader* r) { delete r; }

int32_t lxl_reader_norms(lxl_reader* r, const char* name, int32_t name_len, uint8_t* out) {
  return guarded([&] {
    auto found = findField(*r->postings, std::string_view(name, (size_t)name_len));
    if (!found) return 0;
    if (!found->norms()) return 0;
    NormsReader norms(*r->postings, *found);
    if (const uint8_t* flat = norms.flatBase()) {
      std::memcpy(out, flat, (size_t)r->postings->maxDoc());
      return 1;
    }
    std::memset(out, 0, (size_t)r->postings->maxDoc());
    NormsReader::Iterator it(norms);
    for (int32_t d = it.next(); d != NormsReader::ENDDOC; d = it.next()) out[d] = it.value();
    return 1;
  });
}

int32_t lxl_reader_field_alias(lxl_reader* r, const char* name, int32_t name_len) {
  return guarded([&] {
    std::string_view field(name, (size_t)name_len);
    if (r->postings->findOrdinal(field) >= 0) return 1;
    std::string indexed = schemaName(field);
    return indexed != field && r->postings->findOrdinal(indexed) >= 0 ? 2 : 0;
  });
}

}  // extern "C"

// ---- terms -----------------------------------------------------------------------------

struct lxl_terms {
  MemPool pool;
  const DecodedFieldRecord* info = nullptr;
  std::unique_ptr<TermsEnum> te;
  bool positioned = false;
  bool exhausted = false;
};

namespace {

int32_t current(lxl_terms* t, uint8_t* termOut, int64_t* stats) {
  PackedTerm term = t->te->term();
  std::memcpy(termOut, term.data(), term.size());
  stats[0] = t->te->docFreq();
  stats[1] = t->te->totalTermFreq();
  stats[2] = t->te->ord();
  return (int32_t)term.size();
}

}  // namespace

extern "C" {

lxl_terms* lxl_terms_new(lxl_reader* r, const char* field, int32_t field_len) {
  return guardedPtr<lxl_terms>([&]() -> lxl_terms* {
    auto found = findField(*r->postings, std::string_view(field, (size_t)field_len));
    if (!found) return nullptr;
    auto t = std::make_unique<lxl_terms>();
    t->info = found;
    t->te = std::make_unique<TermsEnum>(t->pool, *r->postings, *t->info);
    return t.release();
  });
}

void lxl_terms_free(lxl_terms* t) { delete t; }

int32_t lxl_term_stats(lxl_reader* r, const char* field, int32_t field_len, const uint8_t* term, int32_t term_len,
                       int64_t* stats) {
  return guarded([&]() -> int32_t {
    auto found = findField(*r->postings, std::string_view(field, (size_t)field_len));
    if (!found) return 0;
    MemPool pool;
    TermsEnum te(pool, *r->postings, *found);
    if (!te.seek(std::string_view((const char*)term, (size_t)term_len))) return 0;
    stats[0] = te.docFreq();
    stats[1] = te.totalTermFreq();
    return 1;
  });
}

int32_t lxl_terms_next(lxl_terms* t, uint8_t* term_out, int64_t* stats) {
  return guarded([&] {
    if (t->exhausted || !t->te->nextTerm()) {
      t->exhausted = true;
      t->positioned = false;
      return -2;
    }
    t->positioned = true;
    return current(t, term_out, stats);
  });
}

int32_t lxl_terms_seek(lxl_terms* t, const uint8_t* target, int32_t target_len, int32_t exact,
                       uint8_t* term_out, int32_t* term_len, int64_t* stats) {
  return guarded([&] {
    std::string_view key((const char*)target, (size_t)target_len);
    t->exhausted = false;
    if (exact) {
      t->positioned = t->te->seek(key);
      if (!t->positioned) return LXL_SEEK_NOT_FOUND;
      *term_len = current(t, term_out, stats);
      return LXL_SEEK_FOUND;
    }
    if (!t->te->seekCeil(key)) {
      t->positioned = false;
      t->exhausted = true;
      return LXL_SEEK_END;
    }
    t->positioned = true;
    *term_len = current(t, term_out, stats);
    return std::string_view(t->te->term()) == key ? LXL_SEEK_FOUND : LXL_SEEK_NOT_FOUND;
  });
}

int32_t lxl_terms_seek_ord(lxl_terms* t, int64_t ord, uint8_t* term_out, int64_t* stats) {
  return guarded([&] {
    if (ord < 0 || ord >= t->info->indexedTotals().numTerms) return fail("lxl: term ordinal out of range");
    t->te->seekOrd(ord);
    t->positioned = true;
    t->exhausted = false;
    return current(t, term_out, stats);
  });
}

}  // extern "C"

// ---- automaton intersection --------------------------------------------------------------

// The dense transition table (state x byte) Luxir's ByteDfa builds for a DFA whose table fits in
// 128 KB, which makes each step one load; null when it does not fit.
static int16_t* denseTable(MemPool& pool, const automaton::ByteDfaRange* ranges, const uint32_t* offsets,
                    uint32_t numStates) {
  if ((size_t)numStates * 256 * sizeof(int16_t) > 128 * 1024) return nullptr;
  int16_t* table = pool.make_arr<int16_t>((size_t)numStates * 256);
  std::fill_n(table, (size_t)numStates * 256, (int16_t)automaton::ByteDfaView::DEAD);
  for (uint32_t s = 0; s < numStates; s++) {
    for (uint32_t r = offsets[s]; r < offsets[s + 1]; r++) {
      for (int32_t b = ranges[r].min; b <= ranges[r].max; b++) table[(size_t)s * 256 + (size_t)b] = (int16_t)ranges[r].dest;
    }
  }
  return table;
}

// The dense table of a DFA (as denseTable), shared through a small per-thread cache: Lucene's fuzzy and
// spell-checking enums intersect the same automaton with every segment, and again on later requests,
// and filling the table (up to 128 KB) costs more than the few terms such an intersection visits.
static std::shared_ptr<const std::vector<int16_t>> sharedDenseTable(const std::vector<automaton::ByteDfaRange>& ranges,
                                                                    const std::vector<uint32_t>& offsets,
                                                                    uint32_t numStates) {
  if ((size_t)numStates * 256 * sizeof(int16_t) > 128 * 1024) return nullptr;
  struct Entry {
    uint64_t hash;
    std::vector<automaton::ByteDfaRange> ranges;
    std::vector<uint32_t> offsets;
    std::shared_ptr<const std::vector<int16_t>> table;
  };
  thread_local std::vector<Entry> cache;  // most recently used last
  uint64_t h = 1469598103934665603ULL;
  auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ULL; };
  for (uint32_t o : offsets) mix(o);
  for (const auto& r : ranges) mix((uint64_t)r.min | ((uint64_t)r.max << 8) | ((uint64_t)(uint32_t)r.dest << 16));
  auto same = [&](const Entry& e) {
    if (e.hash != h || e.offsets != offsets || e.ranges.size() != ranges.size()) return false;
    for (size_t i = 0; i < ranges.size(); i++) {
      if (e.ranges[i].min != ranges[i].min || e.ranges[i].max != ranges[i].max || e.ranges[i].dest != ranges[i].dest) {
        return false;
      }
    }
    return true;
  };
  for (size_t i = cache.size(); i-- > 0;) {
    if (same(cache[i])) {
      auto table = cache[i].table;
      std::rotate(cache.begin() + (ptrdiff_t)i, cache.begin() + (ptrdiff_t)i + 1, cache.end());
      return table;
    }
  }
  auto table = std::make_shared<std::vector<int16_t>>((size_t)numStates * 256, (int16_t)automaton::ByteDfaView::DEAD);
  for (uint32_t st = 0; st < numStates; st++) {
    for (uint32_t r = offsets[st]; r < offsets[st + 1]; r++) {
      for (int32_t b = ranges[r].min; b <= ranges[r].max; b++) (*table)[(size_t)st * 256 + (size_t)b] = (int16_t)ranges[r].dest;
    }
  }
  if (cache.size() == 8) cache.erase(cache.begin());
  cache.push_back({h, ranges, offsets, table});
  return table;
}

// Restricts a DFA, entered at `state` after `prefix`, to the terms that sort strictly after `start`:
// the product with a comparison of the bytes read so far against start, which is still equal to its
// first k bytes or already greater. A byte below start's next one leaves no term after it, so its
// range is dropped; the start term itself and its prefixes are not accepted. Lucene's
// FuzzyTermsEnum resumes its intersection after a start term whenever its competitive bound
// tightens. Rewrites the DFA in place and returns the product state after prefix.
static int32_t restrictAfter(std::vector<automaton::ByteDfaRange>& ranges, std::vector<uint32_t>& offsets,
                             std::vector<uint8_t>& accepts, int32_t state, std::string_view prefix,
                             std::string_view start) {
  const int32_t GREATER = (int32_t)start.size() + 1;
  int32_t k = 0;  // how much of start prefix matches, or GREATER once prefix sorts after it
  size_t common = std::min(prefix.size(), start.size());
  while ((size_t)k < common && prefix[(size_t)k] == start[(size_t)k]) k++;
  if ((size_t)k < common) {
    if ((uint8_t)prefix[(size_t)k] < (uint8_t)start[(size_t)k]) {  // every term after prefix sorts before start
      accepts.assign(1, 0);
      offsets.assign(2, 0);
      ranges.clear();
      return 0;
    }
    k = GREATER;
  } else if (prefix.size() > start.size()) {
    k = GREATER;
  }
  std::vector<automaton::ByteDfaRange> outRanges;
  std::vector<uint32_t> outOffsets{0};
  std::vector<uint8_t> outAccepts;
  boost::unordered_flat_map<int64_t, int32_t> ids;
  std::vector<std::pair<int32_t, int32_t>> pending;  // (dfa state, k) by product state
  auto id = [&](int32_t q, int32_t kk) {
    auto [it, added] = ids.try_emplace((int64_t)q * (GREATER + 1) + kk, (int32_t)pending.size());
    if (added) pending.emplace_back(q, kk);
    return it->second;
  };
  int32_t initial = id(state, k);
  for (size_t p = 0; p < pending.size(); p++) {
    auto [q, kk] = pending[p];
    outAccepts.push_back(kk == GREATER && accepts[(size_t)q] != 0);
    // start's next byte; none once the term is greater, or equal to all of start (any byte then sorts after it)
    int32_t c = kk < (int32_t)start.size() ? (uint8_t)start[(size_t)kk] : -1;
    for (uint32_t r = offsets[(size_t)q]; r < offsets[(size_t)q + 1]; r++) {
      auto [lo, hi, dest] = ranges[r];
      if (c < 0) {
        outRanges.push_back({lo, hi, id(dest, GREATER)});
        continue;
      }
      if (hi < c) continue;
      if (lo <= c) outRanges.push_back({(uint8_t)c, (uint8_t)c, id(dest, kk + 1)});
      if (hi > c) outRanges.push_back({(uint8_t)std::max<int32_t>(lo, c + 1), hi, id(dest, GREATER)});
    }
    outOffsets.push_back((uint32_t)outRanges.size());
  }
  ranges = std::move(outRanges);
  offsets = std::move(outOffsets);
  accepts = std::move(outAccepts);
  return initial;
}

struct lxl_intersect {
  std::unique_ptr<lxl_terms> terms;
  std::shared_ptr<const std::vector<int16_t>> table;  // the dense transitions, shared (see sharedDenseTable)
  std::vector<automaton::ByteDfaRange> ranges;
  std::vector<uint32_t> offsets;
  std::vector<uint8_t> accepts;
  std::string prefix, suffix;
  std::unique_ptr<DfaIntersectEnum> it;
};

extern "C" {

lxl_intersect* lxl_intersect_new(lxl_reader* r, const char* field, int32_t field_len,
                                 int32_t num_states, const uint8_t* accepts,
                                 const int32_t* offsets, const int32_t* ranges,
                                 const uint8_t* prefix, int32_t prefix_len,
                                 const uint8_t* suffix, int32_t suffix_len,
                                 int32_t initial_state,
                                 const uint8_t* start_after, int32_t start_after_len) {
  return guardedPtr<lxl_intersect>([&]() -> lxl_intersect* {
    std::unique_ptr<lxl_terms> terms(lxl_terms_new(r, field, field_len));
    if (!terms) throw std::invalid_argument("lxl: field not in this segment");
    if (num_states <= 0 || initial_state < 0 || initial_state >= num_states) {
      throw std::invalid_argument("lxl: bad automaton");
    }
    if (prefix_len > LXL_MAX_TERM) throw std::invalid_argument("lxl: automaton prefix too long");
    if (start_after_len > LXL_MAX_TERM) throw std::invalid_argument("lxl: start term too long");
    auto x = std::make_unique<lxl_intersect>();
    x->accepts.assign(accepts, accepts + num_states);
    x->offsets.assign(offsets, offsets + num_states + 1);
    int32_t numRanges = offsets[num_states];
    x->ranges.reserve((size_t)numRanges);
    for (int32_t i = 0; i < numRanges; i++) {
      int32_t dest = ranges[3 * i + 2];
      if (dest < 0 || dest >= num_states) throw std::invalid_argument("lxl: bad automaton transition");
      x->ranges.push_back({(uint8_t)ranges[3 * i], (uint8_t)ranges[3 * i + 1], dest});
    }
    x->prefix.assign((const char*)prefix, (size_t)prefix_len);
    x->suffix.assign((const char*)suffix, (size_t)suffix_len);
    if (start_after_len >= 0) {
      std::string_view start((const char*)start_after, (size_t)start_after_len);
      initial_state = restrictAfter(x->ranges, x->offsets, x->accepts, initial_state, x->prefix, start);
      num_states = (int32_t)x->accepts.size();
    }
    x->table = sharedDenseTable(x->ranges, x->offsets, (uint32_t)num_states);
    automaton::ByteDfaView view(x->ranges.data(), x->offsets.data(), x->accepts.data(),
                                x->table ? x->table->data() : nullptr, (uint32_t)num_states);
    DfaScanPlan plan{x->prefix, x->suffix, initial_state};
    x->terms = std::move(terms);
    x->it = std::make_unique<DfaIntersectEnum>(x->terms->pool, *x->terms->te, view, plan);
    return x.release();
  });
}

int32_t lxl_intersect_next(lxl_intersect* x, uint8_t* term_out, int64_t* stats) {
  return guarded([&] {
    if (x->terms->exhausted || !x->it->next()) {
      x->terms->exhausted = true;
      x->terms->positioned = false;
      return -2;
    }
    x->terms->positioned = true;
    return current(x->terms.get(), term_out, stats);
  });
}

lxl_terms* lxl_intersect_terms(lxl_intersect* x) { return x->terms.get(); }

void lxl_intersect_free(lxl_intersect* x) {
  if (x == nullptr) return;
  x->it.reset();  // before the terms enum and pool it uses
  delete x;
}

}  // extern "C"

// ---- postings ----------------------------------------------------------------------------

struct lxl_postings {
  TermsEnum::PostingsState state;
  std::unique_ptr<DocsFreqEnum> freqs;
  std::unique_ptr<DocsPosEnum> docs;
  std::unique_ptr<PosEnum> pos;
  int32_t tf = 0;
  bool positionsRead = true;
};

extern "C" {

lxl_postings* lxl_postings_new(lxl_terms* t, int32_t positions) {
  return guardedPtr<lxl_postings>([&]() -> lxl_postings* {
    if (!t->positioned) throw std::logic_error("lxl: terms enum not positioned");
    auto p = std::make_unique<lxl_postings>();
    p->state = t->te->postingsState();
    // The impact frontier may point into the terms enum's block buffers, which
    // can go away before this enum does; plain iteration does not use it.
    p->state.termImpactFrontier = {};
    if (positions) {
      p->docs = std::make_unique<DocsPosEnum>(p->state);
      p->pos = std::make_unique<PosEnum>(*p->docs);
    } else {
      p->freqs = std::make_unique<DocsFreqEnum>(p->state);
    }
    return p.release();
  });
}

void lxl_postings_free(lxl_postings* p) { delete p; }

int32_t lxl_postings_fill(lxl_postings* p, int32_t target, int32_t* docs, int32_t* freqs,
                          int32_t cap) {
  return guarded([&] {
    auto& e = *p->freqs;
    int32_t d = target < 0 ? e.nextDoc() : e.advance(target);
    int32_t n = 0;
    while (d != PostingsReader::END) {
      docs[n] = d;
      freqs[n] = e.termFreq();
      if (++n == cap) break;
      d = e.nextDoc();
    }
    return n;
  });
}

int32_t lxl_postings_next(lxl_postings* p, int32_t target, int32_t* freq) {
  return guarded([&] {
    auto& e = *p->docs;
    int32_t d = target < 0 ? e.nextDoc() : e.advance(target);
    if (d == PostingsReader::END) return (int32_t)LXL_END;
    p->tf = e.termFreq();
    *freq = p->tf;
    p->positionsRead = false;
    return d;
  });
}

int32_t lxl_postings_positions(lxl_postings* p, int32_t* out, int32_t cap) {
  return guarded([&] {
    if (p->positionsRead) return fail("lxl: positions already read for this doc");
    if (p->tf > cap) return fail("lxl: positions buffer too small");
    p->pos->startPositions();
    for (int32_t i = 0; i < p->tf; i++) out[i] = p->pos->nextPosition();
    p->positionsRead = true;
    return p->tf;
  });
}

}  // extern "C"

// ---- query execution -------------------------------------------------------------------------

namespace {

// Per-segment bitsets for the query's bitset clauses (node 9), by slot and segment ord.
struct SlotTable {
  size_t numSegs = 0;
  std::vector<std::optional<BitDocSet>> sets;  // slot * numSegs + segment ord; empty: no match

  BitDocSet* get(int32_t slot, int32_t seg) {
    size_t i = (size_t)slot * numSegs + (size_t)seg;
    if (slot < 0 || (size_t)seg >= numSegs || i >= sets.size() || !sets[i]) return nullptr;
    return &*sets[i];
  }
};

// Lucene's ordered SpanNearQuery over single distinct terms (node 12), as its SpanScorer counts
// NearSpansOrdered: each position of the first term starts at most one match; every later term
// only moves forward, to its first position at or after the previous term's end; a match counts
// when the gaps between the terms add up to at most slop, and adds 1 / (1 + gaps) to the
// frequency. A term running out of positions ends the document's matches. Luxir's phrase scorer
// runs it with this matcher policy, so planning, impacts and score bounds are the phrase's.
class OrderedMatcher {
  int32_t slop;
  std::span<int32_t> order;    // slots, in query term order
  std::span<int32_t> current;  // by query term order: current position, -1 before the first
  int64_t gaps = 0;
  float freq = 0.0f;
  bool positioned = false;
  bool freqComplete = true;

  template <class S>
  int32_t nextPosition(S& scorer, size_t term) {
    int32_t position = scorer.slotPosEnums[(size_t)order[term]]->nextPosition();
    current[term] = position;
    return position;
  }

  template <class S>
  bool nextMatch(S& scorer) {
    if (!positioned) return false;
    while (nextPosition(scorer, 0) != PostingsReader::END) {
      int64_t previousEnd = (int64_t)current[0] + 1;
      int64_t total = 0;
      for (size_t term = 1; term < order.size(); term++) {
        int32_t position = current[term];
        while ((int64_t)position < previousEnd) position = nextPosition(scorer, term);
        if (position == PostingsReader::END) {
          positioned = false;
          return false;
        }
        total += (int64_t)position - previousEnd;
        previousEnd = (int64_t)position + 1;
      }
      if (total <= (int64_t)slop) {
        gaps = total;
        return true;
      }
    }
    positioned = false;
    return false;
  }

  float matchWeight() const { return 1.0f / (float)(int64_t(1) + gaps); }

 public:
  static constexpr bool IS_SLOPPY = true;

  explicit OrderedMatcher(int32_t slop) : slop(slop) {}

  template <class S>
  void init(S& scorer) {
    assert(scorer.groups.empty());
    order = scorer.pool->template make_span<int32_t>(scorer.slotEnums.size());
    current = scorer.pool->template make_span<int32_t>(scorer.slotEnums.size());
    for (size_t slot = 0; slot < order.size(); slot++) order[(size_t)scorer.ordinals[slot]] = (int32_t)slot;
  }

  template <class S>
  bool matches(S& scorer) {
    freq = 0.0f;
    freqComplete = true;
    positioned = false;
    if (scorer.docid == PostingsReader::END) return false;
    if (scorer.minCompetitiveScore > 0.0f && scorer.simScorer != nullptr
        && !PhraseQuery::ScorerControls::disableDocBoundForTests) {
      // At most one match per position of the first term, each weighing at most 1.
      int64_t maxFreq = scorer.slotEnums[(size_t)order[0]]->termFreq();
      float boundFreq = S::roundUpToFloat(maxFreq);
      if (scorer.simScorer->score(boundFreq, scorer.lookupNorm(scorer.docid)) < scorer.minCompetitiveScore) {
        skipCount(SkipStats::phraseBoundRejects);
        return false;
      }
    }
    skipCount(SkipStats::phraseVerifies);
    for (auto* posEnum : scorer.conjunctionPosEnums) posEnum->startPositions();
    std::fill(current.begin(), current.end(), -1);
    positioned = true;
    if (!nextMatch(scorer)) return false;
    freq = matchWeight();
    freqComplete = false;
    return true;
  }

  template <class S>
  float scoreFreq(S& scorer) {
    if (!freqComplete) {
      while (nextMatch(scorer)) freq += matchWeight();
      freqComplete = true;
    }
    return freq;
  }

  template <class S>
  float getMaxScore(S& scorer, int32_t upTo) {
    if (scorer.simScorer == nullptr) return 0.0f;
    float tier1 = scorer.simScorer->internalWeight();
    if (scorer.impacts.empty() || PhraseQuery::ScorerControls::disableRawBoundsForTests) return tier1;
    int32_t startDoc = scorer.shallowTarget >= 0 ? scorer.shallowTarget : scorer.docid;
    // The sloppy bound (1 + the sum of each term's tf - 1) is at least the first term's tf, which
    // bounds this frequency.
    int64_t freqBound = 1;
    int32_t normLower = 0;
    for (size_t i = 0; i < scorer.impacts.size(); i++) {
      const ImpactsIndex& termImpacts = scorer.impacts[i];
      int32_t startBlock = termImpacts.blockContaining(startDoc);
      if (startBlock >= termImpacts.blockCount()) return tier1;
      int32_t upBlock = termImpacts.blockContaining(upTo);
      if (upBlock >= termImpacts.blockCount()) upBlock = termImpacts.blockCount() - 1;
      if (upBlock < startBlock) return tier1;
      ImpactsIndex::RawRange raw = termImpacts.rawRangeInRange(startBlock, upBlock);
      if (raw.maxTf <= 0 || raw.minNorm == std::numeric_limits<int32_t>::max()) return tier1;
      freqBound += (int64_t)scorer.impactMultiplicities[i] * ((int64_t)raw.maxTf - 1);
      normLower = std::max(normLower, raw.minNorm);
    }
    return scorer.simScorer->score(S::roundUpToFloat(freqBound), normLower);
  }
};

class OrderedPhraseQuery final : public PhraseQuery {
 public:
  using PhraseQuery::PhraseQuery;

  bool exactMatcher() const override { return false; }

  uint64_t hashImpl() const override { return mixHash(PhraseQuery::hashImpl(), std::string_view("ordered")); }

  FilterKeyScope appendFilterKey(FilterKeyBuilder& out, const FilterKeyContext& ctx) const override {
    FilterKeyScope scope = PhraseQuery::appendFilterKey(out, ctx);
    out.appendByte(1);  // ordered: not the phrase over the same terms
    return scope;
  }

  Query::Scorer* makeScorer(MemPool& targetPool, std::span<DocsPosEnum*> slotEnums,
                            std::span<PosEnum*> slotPosEnums, std::span<const int32_t> positions,
                            std::span<const int32_t> ordinals, std::span<DocsPosEnum*> conjunctionEnums,
                            std::span<PosEnum*> conjunctionPosEnums, NormsReader* normsReader,
                            Similarity::BM25Scorer* simScorer, std::span<ImpactsIndex> impacts,
                            std::span<const int32_t> impactMultiplicities, std::span<const int32_t> slotGroup,
                            std::span<RepeatGroup> groups, int64_t approximationCost, float matchCostEstimate,
                            bool exclusionWindowFill) const override {
    return targetPool.make<PhraseScorer<OrderedMatcher>>(
        targetPool, slotEnums, slotPosEnums, positions, ordinals, conjunctionEnums, conjunctionPosEnums,
        normsReader, simScorer, impacts, impactMultiplicities, slotGroup, groups, approximationCost,
        matchCostEstimate, getSlop(), exclusionWindowFill);
  }
};

// Lucene's unordered SpanNearQuery over single distinct terms (node 15), as its SpanScorer counts
// NearSpansUnordered: the terms' current positions sit in Lucene's priority queue (by start, then
// end; the same binary heap, so ties resolve as there); a window matches when the span from the
// queue's top to the furthest end, less the terms' lengths, is at most slop, and adds
// 1 / (1 + (furthest end - top start)) to the frequency; then the top term moves to its next
// position. A term running out of positions ends the document's matches.
class UnorderedMatcher {
  int32_t slop;
  std::span<int32_t> order;    // slots, in query term order
  std::span<int32_t> current;  // by query term order: current position
  std::span<int32_t> heap;     // 1-based heap of query term indexes (Lucene's PriorityQueue)
  int32_t size = 0;
  int64_t maxEnd = -1;
  float freq = 0.0f;
  bool positioned = false;
  bool freqComplete = true;

  // Lucene's lessThan: by start, then end (each term spans one position)
  bool lessThan(int32_t a, int32_t b) const { return current[(size_t)a] < current[(size_t)b]; }

  void upHeap(int32_t i) {
    int32_t node = heap[(size_t)i];
    int32_t j = i >> 1;
    while (j > 0 && lessThan(node, heap[(size_t)j])) {
      heap[(size_t)i] = heap[(size_t)j];
      i = j;
      j >>= 1;
    }
    heap[(size_t)i] = node;
  }

  void downHeap(int32_t i) {
    int32_t node = heap[(size_t)i];
    int32_t j = i << 1;
    int32_t k = j + 1;
    if (k <= size && lessThan(heap[(size_t)k], heap[(size_t)j])) j = k;
    while (j <= size && lessThan(heap[(size_t)j], node)) {
      heap[(size_t)i] = heap[(size_t)j];
      i = j;
      j = i << 1;
      k = j + 1;
      if (k <= size && lessThan(heap[(size_t)k], heap[(size_t)j])) j = k;
    }
    heap[(size_t)i] = node;
  }

  bool atMatch() const {
    int64_t total = (int64_t)order.size();  // each term's span is one position long
    return maxEnd - (int64_t)current[(size_t)heap[1]] - total <= (int64_t)slop;
  }

  // the top term's next position; false when it has none
  template <class S>
  bool nextPosition(S& scorer) {
    int32_t top = heap[1];
    int32_t position = scorer.slotPosEnums[(size_t)order[(size_t)top]]->nextPosition();
    if (position == PostingsReader::END) return false;
    current[(size_t)top] = position;
    maxEnd = std::max(maxEnd, (int64_t)position + 1);
    downHeap(1);
    return true;
  }

  // From a window that matched (or the document's start), the next matching window.
  template <class S>
  bool nextMatch(S& scorer) {
    if (!positioned) return false;
    for (;;) {
      if (!nextPosition(scorer)) {
        positioned = false;
        return false;
      }
      if (atMatch()) return true;
    }
  }

  void addMatch() {
    double width = (double)(maxEnd - (int64_t)current[(size_t)heap[1]]);
    freq = (float)((double)freq + 1.0 / (1.0 + width));
  }

 public:
  static constexpr bool IS_SLOPPY = true;

  explicit UnorderedMatcher(int32_t slop) : slop(slop) {}

  template <class S>
  void init(S& scorer) {
    assert(scorer.groups.empty());
    size_t n = scorer.slotEnums.size();
    order = scorer.pool->template make_span<int32_t>(n);
    current = scorer.pool->template make_span<int32_t>(n);
    heap = scorer.pool->template make_span<int32_t>(n + 1);
    for (size_t slot = 0; slot < n; slot++) order[(size_t)scorer.ordinals[slot]] = (int32_t)slot;
  }

  template <class S>
  bool matches(S& scorer) {
    freq = 0.0f;
    freqComplete = true;
    positioned = false;
    if (scorer.docid == PostingsReader::END) return false;
    if (scorer.minCompetitiveScore > 0.0f && scorer.simScorer != nullptr
        && !PhraseQuery::ScorerControls::disableDocBoundForTests) {
      // Every match after the first follows one move of a term: at most 1 + the sum of each
      // term's tf - 1 of them, each weighing at most 1.
      int64_t maxFreq = 1;
      for (size_t term = 0; term < order.size(); term++) {
        maxFreq += scorer.slotEnums[(size_t)order[term]]->termFreq() - 1;
      }
      if (scorer.simScorer->score(S::roundUpToFloat(maxFreq), scorer.lookupNorm(scorer.docid))
          < scorer.minCompetitiveScore) {
        skipCount(SkipStats::phraseBoundRejects);
        return false;
      }
    }
    skipCount(SkipStats::phraseVerifies);
    for (auto* posEnum : scorer.conjunctionPosEnums) posEnum->startPositions();
    // Lucene's startDocument: each term's first position, added to the queue in query order
    size = 0;
    maxEnd = -1;
    for (size_t term = 0; term < order.size(); term++) {
      int32_t position = scorer.slotPosEnums[(size_t)order[term]]->nextPosition();
      if (position == PostingsReader::END) return false;
      current[term] = position;
      maxEnd = std::max(maxEnd, (int64_t)position + 1);
      heap[(size_t)++size] = (int32_t)term;
      upHeap(size);
    }
    positioned = true;
    if (!atMatch() && !nextMatch(scorer)) return false;
    addMatch();
    freqComplete = false;
    return true;
  }

  template <class S>
  float scoreFreq(S& scorer) {
    if (!freqComplete) {
      while (nextMatch(scorer)) addMatch();
      freqComplete = true;
    }
    return freq;
  }

  template <class S>
  float getMaxScore(S& scorer, int32_t upTo) {
    if (scorer.simScorer == nullptr) return 0.0f;
    float tier1 = scorer.simScorer->internalWeight();
    if (scorer.impacts.empty() || PhraseQuery::ScorerControls::disableRawBoundsForTests) return tier1;
    int32_t startDoc = scorer.shallowTarget >= 0 ? scorer.shallowTarget : scorer.docid;
    // as matches(): 1 + the sum of each term's tf - 1, each match weighing at most 1
    int64_t freqBound = 1;
    int32_t normLower = 0;
    for (size_t i = 0; i < scorer.impacts.size(); i++) {
      const ImpactsIndex& termImpacts = scorer.impacts[i];
      int32_t startBlock = termImpacts.blockContaining(startDoc);
      if (startBlock >= termImpacts.blockCount()) return tier1;
      int32_t upBlock = termImpacts.blockContaining(upTo);
      if (upBlock >= termImpacts.blockCount()) upBlock = termImpacts.blockCount() - 1;
      if (upBlock < startBlock) return tier1;
      ImpactsIndex::RawRange raw = termImpacts.rawRangeInRange(startBlock, upBlock);
      if (raw.maxTf <= 0 || raw.minNorm == std::numeric_limits<int32_t>::max()) return tier1;
      freqBound += (int64_t)scorer.impactMultiplicities[i] * ((int64_t)raw.maxTf - 1);
      normLower = std::max(normLower, raw.minNorm);
    }
    return scorer.simScorer->score(S::roundUpToFloat(freqBound), normLower);
  }
};

class UnorderedPhraseQuery final : public PhraseQuery {
 public:
  using PhraseQuery::PhraseQuery;

  bool exactMatcher() const override { return false; }

  uint64_t hashImpl() const override { return mixHash(PhraseQuery::hashImpl(), std::string_view("unordered")); }

  FilterKeyScope appendFilterKey(FilterKeyBuilder& out, const FilterKeyContext& ctx) const override {
    FilterKeyScope scope = PhraseQuery::appendFilterKey(out, ctx);
    out.appendByte(2);  // unordered: not the phrase or the ordered near over the same terms
    return scope;
  }

  Query::Scorer* makeScorer(MemPool& targetPool, std::span<DocsPosEnum*> slotEnums,
                            std::span<PosEnum*> slotPosEnums, std::span<const int32_t> positions,
                            std::span<const int32_t> ordinals, std::span<DocsPosEnum*> conjunctionEnums,
                            std::span<PosEnum*> conjunctionPosEnums, NormsReader* normsReader,
                            Similarity::BM25Scorer* simScorer, std::span<ImpactsIndex> impacts,
                            std::span<const int32_t> impactMultiplicities, std::span<const int32_t> slotGroup,
                            std::span<RepeatGroup> groups, int64_t approximationCost, float matchCostEstimate,
                            bool exclusionWindowFill) const override {
    return targetPool.make<PhraseScorer<UnorderedMatcher>>(
        targetPool, slotEnums, slotPosEnums, positions, ordinals, conjunctionEnums, conjunctionPosEnums,
        normsReader, simScorer, impacts, impactMultiplicities, slotGroup, groups, approximationCost,
        matchCostEstimate, getSlop(), exclusionWindowFill);
  }
};

// A constant-score clause over a bitset the caller computed per segment (e.g. a numeric range
// from the points index): AllQuery's shape with the bitset as its document source.
class BitsetQuery final : public luxir::Query {
public:
  int32_t slot;
  float boost;
  SlotTable* table;

  BitsetQuery(int32_t slot, float boost, SlotTable* table)
      : Query(QueryKind::TEST), slot(slot), boost(boost), table(table) {}

  bool equalsSameKind(const Query& other) const override {
    auto* b = dynamic_cast<const BitsetQuery*>(&other);
    return b != nullptr && b->slot == slot && b->boost == boost && b->table == table;
  }

  uint64_t hashImpl() const override { return Query::hashImpl() * 31 + (uint64_t)(uint32_t)slot; }

  FilterKeyScope appendFilterKey(FilterKeyBuilder& out, const FilterKeyContext& ctx) const override {
    out.appendKind(kind);
    unused(ctx);
    return FilterKeyScope::UNCACHEABLE;  // the bitset belongs to one request
  }

  // Luxir's scorer over an exact materialized bitset (stateless window fills).
  using Scorer = PointsMaterialize::PointsBitScorer;

  class Supplier final : public Query::ScorerSupplier {
    BitDocSet& set;
    int32_t maxDoc;
    float score;
    bool needsScores;

    class Plan final : public Query::ScorerPlan {
      Supplier& supplier;

    protected:
      Query::Scorer* buildScorer(MemPool& targetPool) override {
        return targetPool.make<BitsetQuery::Scorer>(supplier.set.bits(), supplier.score);
      }

      Query::Scorer* buildIndependentScorer(MemPool& targetPool) override {
        return targetPool.make<BitsetQuery::Scorer>(supplier.set.bits(), supplier.score);
      }

    public:
      [[gnu::cold]] bool supportsReset() const noexcept override {
        return unscoredResetUse() && !supplier.needsScores;
      }

      Plan(Supplier& supplier, const Query::PlanContext& planContext, const Query::ScorerShape& shape,
           int64_t cost)
          : Query::ScorerPlan(planContext, shape, cost), supplier(supplier) {}
    };

  public:
    Supplier(BitDocSet& set, int32_t maxDoc, float score, bool needsScores)
        : set(set), maxDoc(maxDoc), score(score), needsScores(needsScores) {}

    int64_t cost() override { return set.card(); }

    MembershipWork membershipWork(int32_t maxDoc) override {
      unused(maxDoc);
      double matches = (double)cost();
      return {matches, 4 * matches, 0, 32, 64};
    }

    Query::ScorerShape describeScorer(const Query::PlanContext& buildContext) const override {
      unused(buildContext);
      return {
          .matchState = Query::MatchState::NONEMPTY,
          .directKind = Query::DirectScorerKind::OTHER,
          .reportedTwoPhase = Query::ReportedTwoPhase::NO,
          .windowFillClause = Query::ClauseShape::DIRECT,
          .termDisjunctionClause = Query::ClauseShape::NONE,
          .termConjunctionClause = Query::ClauseShape::NONE,
          .independentTerm = Query::IndependentTermAccess::UNSUPPORTED,
          .docsOnly = Query::DocsOnlyAccess::UNSUPPORTED,
          .directDocSet = Query::DirectDocSetAccess::UNSUPPORTED,
      };
    }

    Query::ScorerPlan* resolve(MemPool& planPool, const Query::PlanContext& planContext) override {
      return planPool.make<Plan>(*this, planContext, describeScorer(planContext), cost());
    }

    BulkPlan planBulk(BulkUse use, const BulkScorerContext& bulkContext) override {
      if (bulkContext.requireConstantCount) {
        return {BulkAnswer::NO, BulkAnswer::NO, BulkAnswer::NO, BulkAnswer::NO};
      }
      bool available = !bulkContext.requireFilterConsumption;
      BulkPlan plan{
          available ? BulkAnswer::YES : BulkAnswer::NO,
          available ? BulkAnswer::YES : BulkAnswer::NO,
          BulkAnswer::NO,
          BulkAnswer::NO,
      };
      if (available && !needsScores && isMembershipWindowUse(use)) {
        plan.statelessReposition = BulkAnswer::YES;
      }
      return plan;
    }

    BulkScorer* buildBulk(MemPool& targetPool, const BulkPlan& plan) override {
      assert(plan.available == BulkAnswer::YES);
      unused(plan);
      return targetPool.make<DocSetBulkScorer>(targetPool, &set, maxDoc, score);
    }
  };

  class Weight final : public Query::Weight {
    BitsetQuery& query;
    float score;

  public:
    Weight(Context& context, BitsetQuery& query, int32_t flags, float score)
        : Query::Weight(context, query, flags), query(query), score(score) {
      traits |= IS_CONSTANT_SCORING;
    }

    Query::ScorerSupplier* scorerSupplierImpl(MemPool& targetPool, luxir::IndexReader::Segment& segment,
                                              Query::SupplierExecutionMode executionMode) override {
      unused(executionMode);
      BitDocSet* set = query.table->get(query.slot, segment.ord);
      if (set == nullptr || set->card() == 0) return nullptr;
      return targetPool.make<BitsetQuery::Supplier>(*set, segment.maxDoc(), score, needsScores());
    }

    Query::Scorer* createScorerImpl(luxir::MemPool& targetPool, luxir::IndexReader::Segment& segment) override {
      BitDocSet* set = query.table->get(query.slot, segment.ord);
      if (set == nullptr || set->card() == 0) return nullptr;
      return targetPool.make<BitsetQuery::Scorer>(set->bits(), score);
    }

    CountShortcut countShortcutImpl(IndexReader::Segment& segment, DocSet* domain) override {
      BitDocSet* set = query.table->get(query.slot, segment.ord);
      return countBound(segment, domain, set == nullptr ? 0 : (int64_t)set->card(), CountHow::METADATA);
    }
  };

  BitsetQuery::Weight* createWeight(Context& context, int32_t flags, float multiplier = 1.0f) override {
    return context.pool.make<BitsetQuery::Weight>(context, *this, flags, constantWhenScored(flags, boost * multiplier));
  }
};

// Per-segment doc-values columns (and, where values are raw int64s, points) for the query's
// column-range clauses (node 10), by slot and segment ord.
struct ColumnTable {
  struct Entry {
    PostingsReader* store = nullptr;  // the doc-values store's segment; null: no values here
    std::string_view column;
    PointsReader* points = nullptr;    // optional: the field's points
    int64_t pointsOffset = 0;          // point value = column value + pointsOffset
  };
  size_t numSegs = 0;
  std::vector<Entry> entries;  // slot * numSegs + segment ord

  const Entry* get(int32_t slot, int32_t seg) const {
    size_t i = (size_t)slot * numSegs + (size_t)seg;
    if (slot < 0 || (size_t)seg >= numSegs || i >= entries.size() || entries[i].store == nullptr) return nullptr;
    return &entries[i];
  }
};


// A numeric range over a doc-values column kept in another Luxir segment (the codec's doc-values
// store): Luxir's NumericPredicateQuery planning (sparse verification behind a selective lead,
// zone maps, scans, points materialization) on that segment's column and points. Values are raw
// int64s (ints, longs, dates), as the column and points hold them.
class ColumnRangeQuery final : public luxir::Query {
public:
  int32_t slot;
  int64_t lo, hi;
  ColumnTable* table;
  NumericPredicateQuery predicate;

  ColumnRangeQuery(int32_t slot, int64_t lo, int64_t hi, ColumnTable* table)
      : Query(QueryKind::TEST), slot(slot), lo(lo), hi(hi), table(table),
        predicate("\x01lxl-column", lo, hi) {}

  bool equalsSameKind(const Query& other) const override {
    auto* c = dynamic_cast<const ColumnRangeQuery*>(&other);
    return c != nullptr && c->slot == slot && c->lo == lo && c->hi == hi && c->table == table;
  }

  uint64_t hashImpl() const override { return Query::hashImpl() * 31 + (uint64_t)(uint32_t)slot; }

  FilterKeyScope appendFilterKey(FilterKeyBuilder& out, const FilterKeyContext& ctx) const override {
    out.appendKind(kind);
    unused(ctx);
    return FilterKeyScope::UNCACHEABLE;
  }

  class Weight final : public Query::Weight {
    ColumnRangeQuery& query;
    NumericPredicateQuery::Weight* inner;
    // By segment ord: the match count known when its supplier was made (all of the column's docs,
    // or a single-valued range counted from its points), else -1.
    std::span<int64_t> exactCounts;

  public:
    Weight(Context& context, ColumnRangeQuery& query, int32_t flags, float multiplier)
        : Query::Weight(context, query, flags), query(query) {
      traits |= IS_CONSTANT_SCORING;
      inner = static_cast<NumericPredicateQuery::Weight*>(query.predicate.createWeight(context, flags, multiplier));
      exactCounts = context.pool.make_span<int64_t>(context.topReader.segments().size());
      std::ranges::fill(exactCounts, -1);
    }

    Query::ScorerSupplier* scorerSupplierImpl(MemPool& targetPool, luxir::IndexReader::Segment& segment,
                                              Query::SupplierExecutionMode executionMode) override {
      unused(executionMode);
      const ColumnTable::Entry* e = query.table->get(query.slot, segment.ord);
      if (e == nullptr) return nullptr;
      auto info = findField(*e->store, e->column);
      if (!info) return nullptr;
      auto* reader = targetPool.make<IntColReader>(*e->store, *info);
      if (reader->numValues() == 0) return nullptr;
      const auto* bounds = info->scalarBounds();
      if (bounds == nullptr || bounds->empty()) return nullptr;
      int64_t colMin = bounds->min, colMax = bounds->max;
      auto& pred = query.predicate;
      if (colMax < pred.getLo() || pred.getHi() < colMin) return nullptr;
      std::optional<NumColumnFormat::LeafMeta::RangeSummary> summary;  // without points, as NumericPredicateQuery prices it
      bool allMatch = pred.covers(colMin, colMax);
      int64_t cost = 0;
      PointsReader* points = e->points;
      std::span<const PointsReader::OrdinalRange> pointRanges;
      uint64_t pointValueCount = 0;
      Query::MatchState matchState = Query::MatchState::UNKNOWN;
      if (points != nullptr && points->pointCount() == (uint64_t)reader->numValues()) {
        MemPool scratch;
        auto residuals = scratch.make_span<uint32_t>(points->maxPointsPerLeaf());
        auto values = scratch.make_span<int64_t>(points->maxPointsPerLeaf());
        auto stored = targetPool.make_span<PointsReader::OrdinalRange>(pred.intervals().size());
        // the points' ordinal ranges for the range in point-value space (the planner uses only these)
        PointsReader::ValueRange shifted{pred.getLo() + e->pointsOffset, pred.getHi() + e->pointsOffset};
        size_t n = e->pointsOffset == 0
            ? points->ordinalRanges(pred.intervals(), stored, residuals, values)
            : points->ordinalRanges(std::span<const PointsReader::ValueRange>(&shifted, 1), stored, residuals, values);
        pointRanges = stored.first(n);
        for (const auto& r : pointRanges) pointValueCount += r.end - r.begin;
        uint64_t docCost = pointValueCount;
        if (reader->multiValued()) docCost = std::min<uint64_t>(docCost, reader->docsWithField());
        cost = (int64_t)docCost;
        matchState = pointValueCount == 0 ? Query::MatchState::EMPTY : Query::MatchState::NONEMPTY;
      } else {
        points = nullptr;
        summary = reader->leafMeta().summarizeRange(pred.getLo(), pred.getHi());
        // An exact set's envelope proves rejection, never inclusion in gaps.
        if (pred.isExactSet() && !allMatch) summary->insideLower = summary->insideUpper = 0;
        int64_t possible = reader->numValues() - summary->outside;
        int64_t estimate = pred.isExactSet() ? possible
            : summary->insideLower + (possible - summary->insideLower + 1) / 2;
        cost = std::min<int64_t>(estimate, reader->docsWithField());
        matchState = possible == 0 ? Query::MatchState::EMPTY
                     : summary->insideLower > 0 ? Query::MatchState::NONEMPTY
                                                : Query::MatchState::UNKNOWN;
      }
      exactCounts[(size_t)segment.ord] = allMatch ? reader->docsWithField()
          : points != nullptr && !reader->multiValued() ? (int64_t)pointValueCount : -1;
      return targetPool.make<NumericPredicateQuery::Weight::Supplier>(*inner, targetPool, segment, *reader, summary,
                                                                     cost, matchState, allMatch, points, pointRanges,
                                                                     pointValueCount, std::nullopt);
    }

    // The inner weight would look for the column in the reader's segments, where it is not (it
    // lives in the doc-values store), and count every range as empty: answer from the column's
    // header, or from what its supplier found, and never send a count to that supplier.
    CountShortcut countShortcutImpl(IndexReader::Segment& segment, DocSet* domain) override {
      const ColumnTable::Entry* e = query.table->get(query.slot, segment.ord);
      if (e == nullptr) return {0, CountHow::METADATA};
      if (exactCounts[(size_t)segment.ord] >= 0) {
        return countBound(segment, domain, exactCounts[(size_t)segment.ord], CountHow::METADATA);
      }
      const DecodedFieldRecord* field = e->store->fieldInfo(e->column);
      auto& pred = query.predicate;
      if (field == nullptr || field->numValues == 0 || pred.getHi() < pred.getLo()) return {0, CountHow::METADATA};
      if (const auto* bounds = field->scalarBounds()) {
        if (!pred.intersects(bounds->min, bounds->max)) return {0, CountHow::METADATA};
        if (pred.covers(bounds->min, bounds->max)) {
          return countBound(segment, domain, field->docsWithField, CountHow::METADATA);
        }
      }
      return countBound(segment, domain, field->docsWithField);
    }

    Query::Scorer* createScorerImpl(MemPool& targetPool, luxir::IndexReader::Segment& segment) override {
      auto* supplier = scorerSupplier(targetPool, segment);
      if (supplier == nullptr) return nullptr;
      Query::Demand demand = Query::Demand::fromLeadCost(std::numeric_limits<int64_t>::max());
      return supplier->resolve(targetPool, supplier->makePlanContext(demand))->build(targetPool);
    }

  };

  ColumnRangeQuery::Weight* createWeight(Context& context, int32_t flags, float multiplier = 1.0f) override {
    return context.pool.make<ColumnRangeQuery::Weight>(context, *this, flags, multiplier);
  }
};

// Sortable int64 key of a column value: raw longs (ints, longs, dates, ordinals), or float/double
// bits mapped so that signed comparison follows Float.compare / Double.compare.
static inline int64_t sortKey(int32_t kind, int64_t v) {
  if (kind == LXL_SORT_FLOAT_BITS) {
    int32_t bits = (int32_t)v;
    return (int64_t)(bits ^ ((bits >> 31) & 0x7fffffff));
  }
  if (kind == LXL_SORT_DOUBLE_BITS) return v ^ ((v >> 63) & 0x7fffffffffffffffLL);
  return v;
}

static inline int64_t rawFromSortableNeg(int32_t kind, int64_t s) {
  assert(s < 0);
  if (kind == LXL_SORT_FLOAT_BITS) return (int64_t)(int32_t)((int32_t)s ^ 0x7fffffff);
  return s ^ 0x7fffffffffffffffLL;
}

static inline int64_t negInfSortable(int32_t kind) {
  if (kind == LXL_SORT_FLOAT_BITS) return (int64_t)(int32_t)0x807fffffU;
  return (int64_t)0x800fffffffffffffULL;
}

static inline int64_t negZeroRaw(int32_t kind) {
  if (kind == LXL_SORT_FLOAT_BITS) return (int64_t)std::numeric_limits<int32_t>::min();
  return std::numeric_limits<int64_t>::min();
}

// Float/double range over a doc-values column (node 11) + optional points index.
// Points always store Lucene sortable bits (+ pointsOffset); multi-valued columns also store
// sortable bits, while single-valued columns store raw Float.floatToIntBits / Double.doubleToLongBits.
// Whenever the matching column values form one contiguous raw int64 interval (multi-valued, same-sign,
// unbounded below [* TO hi], or single-sign segment), delegates directly to Luxir's full 5-arm
// NumericPredicateQuery::Weight::Supplier (SPARSE_VERIFY, POINTS, COMPLEMENT, ZONE_MAP, SCAN) with
// exact points ordinal ranges. For general zero-crossing single-valued ranges (e.g. [-20 TO *]),
// uses a cost-planned supplier choosing between two-phase sortKey sparse verification and direct or
// complement PointsMaterialize.
class SortableColumnRangeQuery final : public luxir::Query {
public:
  int32_t slot;
  int32_t valueKind;  // LXL_SORT_FLOAT_BITS or LXL_SORT_DOUBLE_BITS
  int64_t lo, hi;  // sortable int/long bounds (inclusive)
  ColumnTable* table;

  SortableColumnRangeQuery(int32_t slot, int32_t valueKind, int64_t lo, int64_t hi, ColumnTable* table)
      : Query(QueryKind::TEST), slot(slot), valueKind(valueKind), lo(lo), hi(hi), table(table) {}

  bool recoverableAsPredicate() const noexcept override { return true; }

  bool equalsSameKind(const Query& other) const override {
    auto* c = dynamic_cast<const SortableColumnRangeQuery*>(&other);
    return c != nullptr && c->slot == slot && c->valueKind == valueKind && c->lo == lo && c->hi == hi &&
           c->table == table;
  }

  uint64_t hashImpl() const override {
    uint64_t h = Query::hashImpl() * 31 + (uint64_t)(uint32_t)slot;
    h = h * 31 + (uint64_t)(uint32_t)valueKind;
    h = h * 31 + (uint64_t)lo;
    return h * 31 + (uint64_t)hi;
  }

  FilterKeyScope appendFilterKey(FilterKeyBuilder& out, const FilterKeyContext& ctx) const override {
    out.appendKind(kind);
    unused(ctx);
    return FilterKeyScope::UNCACHEABLE;
  }

  static std::optional<std::pair<int64_t, int64_t>> singleColumnRange(
      bool multiValued, int32_t kind, int64_t lo, int64_t hi, int64_t colMin, int64_t colMax) {
    if (multiValued || lo >= 0) return std::pair<int64_t, int64_t>{lo, hi};
    if (hi < 0) return std::pair<int64_t, int64_t>{rawFromSortableNeg(kind, hi), rawFromSortableNeg(kind, lo)};
    // lo < 0 && hi >= 0:
    // Double.doubleToLongBits / Float.floatToIntBits never writes negative NaNs, so every raw value
    // < 0 is in [-Inf, -0.0], making [-Inf, hi] one contiguous raw interval [negZeroRaw, hi].
    if (lo <= negInfSortable(kind)) return std::pair<int64_t, int64_t>{negZeroRaw(kind), hi};
    if (colMin >= 0) return std::pair<int64_t, int64_t>{0, hi};
    if (colMax < 0) return std::pair<int64_t, int64_t>{negZeroRaw(kind), rawFromSortableNeg(kind, lo)};
    return std::nullopt;
  }

  // Two-phase sparse verifier for single-valued raw IEEE float/double columns crossing zero.
  class VerifyScorer final : public Query::ConstantScorer {
    IntColReader::SparseIterator iter;
    int32_t kind;
    int64_t lo;
    uint64_t width;
    int32_t maxDoc;
    bool dense;
    int32_t docid = -1;

    LUXIR_INLINE bool matchesValue(int64_t v) const {
      int64_t sk = sortKey(kind, v);
      return (uint64_t)(sk - lo) <= width;
    }

  public:
    VerifyScorer(IntColReader& reader, int32_t kind, int64_t lo, int64_t hi, int32_t maxDoc, float constantScore)
        : Query::ConstantScorer(constantScore),
          iter(reader),
          kind(kind),
          lo(lo),
          width((uint64_t)hi - (uint64_t)lo),
          maxDoc(maxDoc),
          dense(reader.docsReader().allRows()) {}

    [[gnu::cold]] void reset() override {
      iter.reset();
      docid = -1;
    }

    int32_t approximationNext() override {
      if (dense) return docid = (docid + 1 < maxDoc) ? (docid + 1) : PostingsReader::END;
      return docid = iter.next();
    }

    int32_t approximationAdvance(int32_t target) override {
      if (dense) return docid = (target < maxDoc) ? target : PostingsReader::END;
      return docid = iter.advance(target);
    }

    int32_t approximationDocId() override { return docid; }

    bool matches() override {
      if (docid == PostingsReader::END) return false;
      int32_t rank = dense ? docid : iter.rank();
      return matchesValue(iter.values().valueAt(rank));
    }

    float matchCost() override { return 4.0f; }

    int32_t next() override {
      if (dense) {
        auto& values = iter.values();
        while (++docid < maxDoc) {
          if (matchesValue(values.valueAt(docid))) return docid;
        }
        return docid = PostingsReader::END;
      }
      return docid = iter.nextWhere([this](int32_t, int32_t rank) LUXIR_INLINE {
        return matchesValue(iter.values().valueAt(rank));
      });
    }

    int32_t advance(int32_t target) override {
      assert(docid < target);
      if (dense) {
        auto& values = iter.values();
        for (docid = target; docid < maxDoc; docid++) {
          if (matchesValue(values.valueAt(docid))) return docid;
        }
        return docid = PostingsReader::END;
      }
      docid = iter.advance(target);
      if (docid == PostingsReader::END) return docid;
      if (matchesValue(iter.values().valueAt(iter.rank()))) return docid;
      return docid = iter.nextWhere([this](int32_t, int32_t rank) LUXIR_INLINE {
        return matchesValue(iter.values().valueAt(rank));
      });
    }

    int32_t docId() override { return docid; }

    int32_t advanceApproximationWindow(int32_t min, int32_t max) override {
      if (min >= max) return max;
      if (docid < min) return approximationAdvance(min);
      return docid;
    }

    int32_t advanceWindow(int32_t min, int32_t max) override {
      if (min >= max) return max;
      if (docid < min) {
        if (dense) {
          docid = min;
        } else {
          docid = iter.advance(min);
        }
      }
      if (docid >= max) return docid;
      if (dense) {
        auto& values = iter.values();
        while (docid < max && !matchesValue(values.valueAt(docid))) docid++;
        return docid >= maxDoc ? (docid = PostingsReader::END) : docid;
      }
      if (matchesValue(iter.values().valueAt(iter.rank()))) return docid;
      return docid = iter.nextWhere([this, max](int32_t doc, int32_t rank) LUXIR_INLINE {
        return doc >= max || matchesValue(iter.values().valueAt(rank));
      });
    }

    void intersectCandidateBits(std::span<uint64_t> words, int32_t min) override {
      if (dense) {
        auto& values = iter.values();
        for (size_t w = 0; w < words.size(); w++) {
          uint64_t candidates = words[w];
          while (candidates != 0) {
            int32_t bit = (int32_t)std::countr_zero(candidates);
            int32_t doc = min + (int32_t)(w * 64) + bit;
            if (!matchesValue(values.valueAt(doc))) words[w] &= ~(1ULL << bit);
            candidates &= candidates - 1;
          }
        }
        return;
      }
      int32_t current = docid;
      for (size_t w = 0; w < words.size(); w++) {
        uint64_t candidates = words[w];
        while (candidates != 0) {
          int32_t bit = (int32_t)std::countr_zero(candidates);
          int32_t doc = min + (int32_t)(w * 64) + bit;
          if (current < doc) current = iter.advance(doc);
          if (current != doc || !matchesValue(iter.values().valueAt(iter.rank()))) words[w] &= ~(1ULL << bit);
          candidates &= candidates - 1;
        }
      }
      docid = current;
    }
  };

  // Cost-planned supplier for general zero-crossing single-valued float/double ranges.
  class CrossingSupplier final : public Query::ScorerSupplier {
    IntColReader& reader;
    int32_t kind;
    int64_t lo, hi;
    int32_t maxDoc;
    float constantScore;
    PointsReader* points;
    std::span<const PointsReader::OrdinalRange> pointRanges;
    uint64_t pointValueCount;
    int64_t estimatedCost;

    bool shouldComplement() const {
      return points != nullptr && !reader.multiValued() && pointValueCount > (uint64_t)reader.docsWithField() * 3 / 4;
    }

    PointsMaterialize::Materialized materialize(MemPool& pool) const {
      assert(points != nullptr);
      auto docScratch = pool.make_span<uint32_t>(points->maxPointsPerLeaf());
      if (shouldComplement()) {
        auto words = pool.make_span<uint64_t>(FixedBitSet::sizeInWords(maxDoc));
        std::fill(words.begin(), words.end(), 0);
        FixedBitSet bits(words.data(), maxDoc);
        if (reader.docsReader().allRows()) {
          PointsMaterialize::setRun(bits, 0, maxDoc);
        } else if (const auto* bitmap = reader.docsReader().bitset()) {
          int32_t maxWords = (int32_t)FixedBitSet::sizeInWords(maxDoc);
          for (uint16_t bi = 0; bi < bitmap->nBuckets; bi++) {
            const auto& desc = bitmap->descriptors[bi];
            int32_t baseWord = (int32_t)desc.upperBits << 10;
            if (baseWord >= maxWords) break;
            int32_t card = (int32_t)desc.size + 1;
            if (card <= (int32_t)screaming::BitSet::BUCKET_SPARSE_MAX) {
              int32_t baseDoc = (int32_t)desc.upperBits << screaming::BitSet::BUCKET_BITS;
              const uint16_t* vals = reinterpret_cast<const uint16_t*>(bitmap->start + desc.offset);
              for (int32_t j = 0; j < card; j++) {
                int32_t d = baseDoc + (int32_t)vals[j];
                if (d < maxDoc) bits.set(d);
              }
            } else {
              int32_t nWords = std::min<int32_t>(1024, maxWords - baseWord);
              memcpy(bits.words + baseWord, bitmap->start + desc.offset, (size_t)nWords * sizeof(uint64_t));
            }
          }
        }
        auto clearDoc = [&bits](int32_t d) { bits.clear(d); };
        auto clearRun = [&bits](int32_t a, int32_t b) { PointsMaterialize::clearRun(bits, a, b); };
        auto clearWord = [&bits](int32_t w, uint64_t m) { bits.words[w] &= ~m; };
        uint64_t cursor = 0;
        for (const auto& r : pointRanges) {
          points->emitOrdinalRange(cursor, r.begin, docScratch, clearDoc, clearRun, clearWord);
          cursor = r.end;
        }
        points->emitOrdinalRange(cursor, points->pointCount(), docScratch, clearDoc, clearRun, clearWord);
        return {{}, words.data()};
      }
      if (PointsMaterialize::useBitset(pointValueCount, maxDoc)) {
        auto words = pool.make_span<uint64_t>(FixedBitSet::sizeInWords(maxDoc));
        std::fill(words.begin(), words.end(), 0);
        FixedBitSet bits(words.data(), maxDoc);
        for (const auto& r : pointRanges) {
          points->emitOrdinalRange(
              r.begin, r.end, docScratch, [&bits](int32_t d) { bits.set(d); },
              [&bits](int32_t a, int32_t b) { PointsMaterialize::setRun(bits, a, b); },
              [&bits](int32_t w, uint64_t m) { bits.words[w] |= m; });
        }
        return {{}, words.data()};
      }
      auto docs = pool.make_span<int32_t>((size_t)pointValueCount);
      size_t size = 0;
      for (const auto& r : pointRanges) {
        points->emitOrdinalRange(
            r.begin, r.end, docScratch, [&docs, &size](int32_t d) { docs[size++] = d; },
            [&docs, &size](int32_t a, int32_t b) {
              for (int32_t d = a; d < b; d++) docs[size++] = d;
            },
            [&docs, &size](int32_t w, uint64_t m) {
              while (m != 0) {
                docs[size++] = w * 64 + (int32_t)std::countr_zero(m);
                m &= m - 1;
              }
            });
      }
      boost::sort::spreadsort::integer_sort(docs.begin(), docs.begin() + size);
      return {docs.first(size), nullptr};
    }

    bool choosePoints(const Query::PlanContext& ctx) const {
      if (points == nullptr) return false;
      bool comp = shouldComplement();
      uint64_t emitted = comp ? (points->pointCount() - pointValueCount) : pointValueCount;
      double ptsPrice = PointsMaterialize::price(emitted, maxDoc, comp);
      double cands = ctx.demand.expectedCandidates >= 0 ? ctx.demand.expectedCandidates : (double)ctx.demand.candidates;
      cands = std::min(cands, (double)reader.docsWithField());
      double verPrice = PointsMaterialize::verifyPrice(cands, ctx.demand);
      return ptsPrice < verPrice;
    }

    Query::ScorerShape shapeFor(bool usePoints) const {
      bool twoPhase = !usePoints;
      return {
          .matchState = points != nullptr ? Query::MatchState::NONEMPTY : Query::MatchState::UNKNOWN,
          .directKind = Query::DirectScorerKind::OTHER,
          .reportedTwoPhase = twoPhase ? Query::ReportedTwoPhase::YES : Query::ReportedTwoPhase::NO,
          .windowFillClause = Query::ClauseShape::DIRECT,
          .termDisjunctionClause = Query::ClauseShape::NONE,
          .termConjunctionClause = Query::ClauseShape::NONE,
          .independentTerm = Query::IndependentTermAccess::UNSUPPORTED,
          .docsOnly = Query::DocsOnlyAccess::UNSUPPORTED,
          .directDocSet = Query::DirectDocSetAccess::UNSUPPORTED,
          .membershipConsumption = twoPhase ? Query::MembershipConsumption::CANDIDATES
                                            : Query::MembershipConsumption::WINDOWS,
          .verificationPoints = twoPhase ? std::optional<double>(PointsMaterialize::VERIFY_POINTS) : std::nullopt,
      };
    }

    class Plan final : public Query::ScorerPlan {
      CrossingSupplier& supplier;
      bool usePoints;

    protected:
      Query::Scorer* buildScorer(MemPool& targetPool) override {
        if (usePoints) {
          return PointsMaterialize::scorerFor(targetPool, supplier.materialize(targetPool), supplier.maxDoc,
                                              supplier.constantScore);
        }
        return targetPool.make<VerifyScorer>(supplier.reader, supplier.kind, supplier.lo, supplier.hi, supplier.maxDoc,
                                             supplier.constantScore);
      }

    public:
      Plan(CrossingSupplier& supplier, const Query::PlanContext& ctx, const Query::ScorerShape& shape, bool usePoints)
          : Query::ScorerPlan(ctx, shape, supplier.estimatedCost), supplier(supplier), usePoints(usePoints) {}
    };

  public:
    CrossingSupplier(IntColReader& reader, int32_t kind, int64_t lo, int64_t hi, int32_t maxDoc, float constantScore,
                     PointsReader* points, std::span<const PointsReader::OrdinalRange> pointRanges,
                     uint64_t pointValueCount)
        : reader(reader),
          kind(kind),
          lo(lo),
          hi(hi),
          maxDoc(maxDoc),
          constantScore(constantScore),
          points(points),
          pointRanges(pointRanges),
          pointValueCount(pointValueCount),
          estimatedCost(points != nullptr ? (int64_t)pointValueCount : (int64_t)reader.docsWithField()) {}

    int64_t cost() override { return estimatedCost; }

    Query::ScorerShape describeScorer(const Query::PlanContext& ctx) const override {
      return shapeFor(choosePoints(ctx));
    }

    Query::ScorerPlan* resolve(MemPool& planPool, const Query::PlanContext& ctx) override {
      bool usePts = choosePoints(ctx);
      return planPool.make<Plan>(*this, ctx, shapeFor(usePts), usePts);
    }

    BulkPlan planBulk(BulkUse use, const BulkScorerContext& bulkContext) override {
      unused(use);
      if (points == nullptr || bulkContext.requireConstantCount || bulkContext.requireFilterConsumption) {
        return {BulkAnswer::NO, BulkAnswer::NO, BulkAnswer::NO, BulkAnswer::NO};
      }
      return {BulkAnswer::YES, BulkAnswer::YES, BulkAnswer::NO, BulkAnswer::NO};
    }

    BulkScorer* buildBulk(MemPool& targetPool, const BulkPlan& plan) override {
      assert(plan.available == BulkAnswer::YES && points != nullptr);
      unused(plan);
      return PointsMaterialize::bulkFor(targetPool, materialize(targetPool), maxDoc, constantScore);
    }
  };

  class Weight final : public Query::Weight {
    SortableColumnRangeQuery& query;
    Context& weightContext;
    int32_t weightFlags;
    float weightMultiplier;
    float constantScore;
    std::span<int64_t> exactCounts;

  public:
    Weight(Context& context, SortableColumnRangeQuery& query, int32_t flags, float multiplier)
        : Query::Weight(context, query, flags),
          query(query),
          weightContext(context),
          weightFlags(flags),
          weightMultiplier(multiplier),
          constantScore(constantWhenScored(flags, multiplier)) {
      traits |= IS_CONSTANT_SCORING;
      exactCounts = context.pool.make_span<int64_t>(context.topReader.segments().size());
      std::ranges::fill(exactCounts, -1);
    }

    Query::ScorerSupplier* scorerSupplierImpl(MemPool& targetPool, luxir::IndexReader::Segment& segment,
                                              Query::SupplierExecutionMode executionMode) override {
      unused(executionMode);
      if (query.lo > query.hi) return nullptr;
      const ColumnTable::Entry* e = query.table->get(query.slot, segment.ord);
      if (e == nullptr) return nullptr;
      auto info = findField(*e->store, e->column);
      if (!info) return nullptr;
      auto* reader = targetPool.make<IntColReader>(*e->store, *info);
      if (reader->numValues() == 0) return nullptr;
      const auto* bounds = info->scalarBounds();
      if (bounds == nullptr || bounds->empty()) return nullptr;
      int64_t colMin = bounds->min, colMax = bounds->max;

      PointsReader* points = e->points;
      std::span<const PointsReader::OrdinalRange> pointRanges;
      uint64_t pointValueCount = 0;
      if (points != nullptr && points->pointCount() == (uint64_t)reader->numValues()) {
        MemPool scratch;
        auto residuals = scratch.make_span<uint32_t>(points->maxPointsPerLeaf());
        auto values = scratch.make_span<int64_t>(points->maxPointsPerLeaf());
        auto stored = targetPool.make_span<PointsReader::OrdinalRange>(1);
        PointsReader::ValueRange ptRange{query.lo + e->pointsOffset, query.hi + e->pointsOffset};
        size_t n = points->ordinalRanges(std::span<const PointsReader::ValueRange>(&ptRange, 1), stored, residuals,
                                         values);
        pointRanges = stored.first(n);
        for (const auto& r : pointRanges) pointValueCount += r.end - r.begin;
        if (pointValueCount == 0) {
          exactCounts[(size_t)segment.ord] = 0;
          return nullptr;
        }
      } else {
        points = nullptr;
      }

      if (auto single = singleColumnRange(reader->multiValued(), query.valueKind, query.lo, query.hi, colMin, colMax)) {
        int64_t colLo = single->first, colHi = single->second;
        if (colMax < colLo || colHi < colMin) {
          exactCounts[(size_t)segment.ord] = 0;
          return nullptr;
        }
        auto* pred = targetPool.make<NumericPredicateQuery>("\x01lxl-column", colLo, colHi);
        auto* inner = static_cast<NumericPredicateQuery::Weight*>(
            pred->createWeight(weightContext, weightFlags, weightMultiplier));
        bool allMatch = pred->covers(colMin, colMax);
        std::optional<NumColumnFormat::LeafMeta::RangeSummary> summary;
        int64_t cost = 0;
        Query::MatchState matchState = Query::MatchState::UNKNOWN;
        if (points != nullptr) {
          uint64_t docCost = pointValueCount;
          if (reader->multiValued()) docCost = std::min<uint64_t>(docCost, reader->docsWithField());
          cost = (int64_t)docCost;
          matchState = Query::MatchState::NONEMPTY;
        } else {
          summary = reader->leafMeta().summarizeRange(colLo, colHi);
          int64_t possible = reader->numValues() - summary->outside;
          int64_t estimate = summary->insideLower + (possible - summary->insideLower + 1) / 2;
          cost = std::min<int64_t>(estimate, reader->docsWithField());
          matchState = possible == 0 ? Query::MatchState::EMPTY
                       : summary->insideLower > 0 ? Query::MatchState::NONEMPTY
                                                  : Query::MatchState::UNKNOWN;
        }
        exactCounts[(size_t)segment.ord] = allMatch ? reader->docsWithField()
            : points != nullptr && !reader->multiValued() ? (int64_t)pointValueCount : -1;
        return targetPool.make<NumericPredicateQuery::Weight::Supplier>(*inner, targetPool, segment, *reader, summary,
                                                                       cost, matchState, allMatch, points, pointRanges,
                                                                       pointValueCount, std::nullopt);
      }

      // Fast Path 2: single-valued zero-crossing float/double range with lo > -Inf and both signs in segment.
      if (points != nullptr) {
        exactCounts[(size_t)segment.ord] = (int64_t)pointValueCount;
      }
      return targetPool.make<CrossingSupplier>(*reader, query.valueKind, query.lo, query.hi, segment.maxDoc(),
                                               constantScore, points, pointRanges, pointValueCount);
    }

    CountShortcut countShortcutImpl(IndexReader::Segment& segment, DocSet* domain) override {
      if (query.lo > query.hi) return {0, CountHow::METADATA};
      const ColumnTable::Entry* e = query.table->get(query.slot, segment.ord);
      if (e == nullptr) return {0, CountHow::METADATA};
      if (exactCounts[(size_t)segment.ord] >= 0) {
        return countBound(segment, domain, exactCounts[(size_t)segment.ord], CountHow::METADATA);
      }
      const DecodedFieldRecord* field = e->store->fieldInfo(e->column);
      if (field == nullptr || field->numValues == 0) return {0, CountHow::METADATA};
      if (e->points != nullptr && !field->endValueRanks() && e->points->pointCount() == (uint64_t)field->numValues) {
        MemPool scratch;
        auto residuals = scratch.make_span<uint32_t>(e->points->maxPointsPerLeaf());
        auto values = scratch.make_span<int64_t>(e->points->maxPointsPerLeaf());
        PointsReader::OrdinalRange stored[1];
        PointsReader::ValueRange ptRange{query.lo + e->pointsOffset, query.hi + e->pointsOffset};
        size_t n = e->points->ordinalRanges(std::span<const PointsReader::ValueRange>(&ptRange, 1), stored, residuals,
                                            values);
        int64_t total = 0;
        for (size_t i = 0; i < n; i++) total += (int64_t)(stored[i].end - stored[i].begin);
        exactCounts[(size_t)segment.ord] = total;
        return countBound(segment, domain, total, CountHow::METADATA);
      }
      return countBound(segment, domain, field->docsWithField);
    }

    Query::Scorer* createScorerImpl(MemPool& targetPool, luxir::IndexReader::Segment& segment) override {
      auto* supplier = scorerSupplier(targetPool, segment);
      if (supplier == nullptr) return nullptr;
      Query::Demand demand = Query::Demand::fromLeadCost(std::numeric_limits<int64_t>::max());
      return supplier->resolve(targetPool, supplier->makePlanContext(demand))->build(targetPool);
    }
  };

  SortableColumnRangeQuery::Weight* createWeight(Context& context, int32_t flags, float multiplier = 1.0f) override {
    return context.pool.make<SortableColumnRangeQuery::Weight>(context, *this, flags, multiplier);
  }
};

// Little-endian reader over the query bytes (see LxlQuery.java for the format).
struct QueryParser {
  const char* p;
  const char* end;
  MemPool& pool;
  SlotTable* slots;  // null: bitset clauses not allowed
  ColumnTable* columns = nullptr;  // null: column-range clauses not allowed

  struct TermStat {
    std::string_view field, term;
    Similarity::TermStats stats;
  };
  struct FieldStat {
    std::string_view field;
    Similarity::FieldStats stats;
  };
  std::vector<FieldStat> fields;
  std::vector<TermStat> terms;
  IndexReader* reader = nullptr;  // resolves field names; null: names as given

  void need(size_t n) {
    if ((size_t)(end - p) < n) throw std::invalid_argument("lxl: truncated query");
  }
  template <typename T>
  T get() {
    need(sizeof(T));
    T v;
    std::memcpy(&v, p, sizeof(T));
    p += sizeof(T);
    return v;
  }
  // A field name: as given if the reader has it, else its schema name (native text fields).
  std::string_view field() {
    std::string_view name = str();
    if (reader == nullptr || reader->field(name).exists()) return name;
    std::string indexed = schemaName(name);
    if (indexed == name) return name;
    auto copy = pool.make_span<char>(indexed.size());
    std::memcpy(copy.data(), indexed.data(), indexed.size());
    return {copy.data(), copy.size()};
  }

  std::string_view str() {
    int32_t n = get<int32_t>();
    if (n < 0) throw std::invalid_argument("lxl: bad string");
    need((size_t)n);
    std::string_view s(p, (size_t)n);
    p += n;
    return s;
  }

  void header() {
    if (get<uint32_t>() != 0x3151584cu) throw std::invalid_argument("lxl: bad query magic");
    int32_t n = get<int32_t>();
    for (int32_t i = 0; i < n; i++) {
      FieldStat f;
      f.field = field();
      f.stats.docsWithField = get<int64_t>();
      f.stats.sumTotalTermFreq = get<int64_t>();
      f.stats.sumDocFreq = get<int64_t>();
      fields.push_back(f);
    }
  }

  Query* node() {
    uint8_t kind = get<uint8_t>();
    switch (kind) {
      case 1: {  // term
        std::string_view field = this->field();
        std::string_view term = str();
        Similarity::TermStats s;
        s.docFreq = get<int64_t>();
        s.totalTermFreq = get<int64_t>();
        terms.push_back({field, term, s});
        return pool.make<TermQuery>(field, term);
      }
      case 2: {  // boolean
        int32_t msm = get<int32_t>();
        int32_t counts[4];
        for (auto& c : counts) {
          c = get<int32_t>();
          if (c < 0) throw std::invalid_argument("lxl: bad clause count");
        }
        std::span<Query*> groups[4];
        for (int g = 0; g < 4; g++) {
          groups[g] = {pool.make_arr<Query*>((size_t)counts[g]), (size_t)counts[g]};
          for (int32_t i = 0; i < counts[g]; i++) groups[g][(size_t)i] = node();
        }
        return pool.make<BooleanQuery>(groups[0], groups[1], groups[2], groups[3], msm);
      }
      case 3: {  // phrase
        std::string_view field = this->field();
        int32_t slop = get<int32_t>();
        int32_t n = get<int32_t>();
        if (n < 2) throw std::invalid_argument("lxl: phrase needs two terms");
        auto* words = pool.make_arr<std::string_view>((size_t)n);
        auto* positions = pool.make_arr<int32_t>((size_t)n);
        for (int32_t i = 0; i < n; i++) {
          positions[i] = get<int32_t>();
          words[i] = str();
          Similarity::TermStats s;
          s.docFreq = get<int64_t>();
          s.totalTermFreq = get<int64_t>();
          terms.push_back({field, words[i], s});
        }
        return pool.make<PhraseQuery>(field, std::span<std::string_view>(words, (size_t)n),
                                      std::span<const int32_t>(positions, (size_t)n), slop);
      }
      case 14: {  // disjunction max (Lucene's DisjunctionMaxQuery)
        float tie = get<float>();
        int32_t n = get<int32_t>();
        if (n < 1) throw std::invalid_argument("lxl: dismax needs a disjunct");
        std::span<Query*> disjuncts{pool.make_arr<Query*>((size_t)n), (size_t)n};
        for (int32_t i = 0; i < n; i++) disjuncts[(size_t)i] = node();
        return DisMaxQuery::make(pool, disjuncts, tie);
      }
      case 12:    // ordered span near over single distinct terms (Lucene's SpanNearQuery)
      case 15: {  // the same, unordered
        std::string_view field = this->field();
        int32_t slop = get<int32_t>();
        int32_t n = get<int32_t>();
        if (n < 2) throw std::invalid_argument("lxl: span near needs two terms");
        if (slop < 0) throw std::invalid_argument("lxl: bad span slop");
        auto* words = pool.make_arr<std::string_view>((size_t)n);
        auto* positions = pool.make_arr<int32_t>((size_t)n);
        for (int32_t i = 0; i < n; i++) {
          positions[i] = i;
          words[i] = str();
          for (int32_t j = 0; j < i; j++) {
            if (words[j] == words[i]) throw std::invalid_argument("lxl: repeated span term");
          }
          Similarity::TermStats s;
          s.docFreq = get<int64_t>();
          s.totalTermFreq = get<int64_t>();
          terms.push_back({field, words[i], s});
        }
        if (kind == 15) {
          return pool.make<UnorderedPhraseQuery>(field, std::span<std::string_view>(words, (size_t)n),
                                                 std::span<const int32_t>(positions, (size_t)n), slop);
        }
        return pool.make<OrderedPhraseQuery>(field, std::span<std::string_view>(words, (size_t)n),
                                             std::span<const int32_t>(positions, (size_t)n), slop);
      }
      case 13: {  // constant-score byte DFA (a wildcard/regexp), walked over each segment's terms
        std::string_view field = this->field();
        const char* keyStart = p;
        int32_t n = get<int32_t>();
        std::string_view accepts = str();
        if (n <= 0 || accepts.size() != (size_t)n) throw std::invalid_argument("lxl: bad automaton");
        auto* offsets = pool.make_arr<uint32_t>((size_t)n + 1);
        for (int32_t i = 0; i <= n; i++) {
          int32_t o = get<int32_t>();
          if (o < 0 || (i == 0 ? o != 0 : (uint32_t)o < offsets[i - 1])) throw std::invalid_argument("lxl: bad automaton");
          offsets[i] = (uint32_t)o;
        }
        auto* ranges = pool.make_arr<automaton::ByteDfaRange>(offsets[n]);
        for (uint32_t i = 0; i < offsets[n]; i++) {
          int32_t lo = get<int32_t>(), hi = get<int32_t>(), dest = get<int32_t>();
          if (lo < 0 || hi > 255 || lo > hi || dest < 0 || dest >= n) {
            throw std::invalid_argument("lxl: bad automaton transition");
          }
          ranges[i] = {(uint8_t)lo, (uint8_t)hi, dest};
        }
        std::string_view prefix = str();
        int32_t initial = get<int32_t>();
        std::string_view suffix = str();
        if (initial < 0 || initial >= n || prefix.size() > LXL_MAX_TERM) throw std::invalid_argument("lxl: bad automaton");
        // The encoded automaton is the query's identity (its cache keys and equality).
        std::string_view key(keyStart, (size_t)(p - keyStart));
        automaton::ByteDfaView view(ranges, offsets, (const uint8_t*)accepts.data(),
                                    denseTable(pool, ranges, offsets, (uint32_t)n), (uint32_t)n);
        DfaScanPlan plan{prefix, suffix, initial};
        auto* q = pool.make<AutomatonQuery>(field, AutomatonQuery::Kind::REGEX, false, key, view,
                                            automaton::ByteDfaKind::NORMAL, std::string_view(), plan);
        return pool.make<ConstantScoreQuery>(q, 1.0f);
      }
      case 4: {  // boost
        float boost = get<float>();
        return pool.make<BoostQuery>(node(), boost);
      }
      case 5: {  // constant score
        float score = get<float>();
        return pool.make<ConstantScoreQuery>(node(), score);
      }
      case 6:
        return pool.make<MatchNoDocsQuery>();
      case 7:
        return pool.make<AllQuery>();
      case 8: {  // constant-score prefix (Lucene's constant-score multi-term rewrite)
        std::string_view field = this->field();
        std::string_view prefix = str();
        return pool.make<ConstantScoreQuery>(pool.make<PrefixQuery>(field, prefix), 1.0f);
      }
      case 11: {  // constant-score explicit term set (an expanded wildcard/regexp), sorted unique
        std::string_view field = this->field();
        int32_t n = get<int32_t>();
        if (n <= 0) throw std::invalid_argument("lxl: empty term set");
        auto* terms = pool.make_arr<std::string_view>((size_t)n);
        for (int32_t i = 0; i < n; i++) terms[i] = str();
        return pool.make<ConstantScoreQuery>(
            pool.make<TermInSetQuery>(field, std::span<const std::string_view>(terms, (size_t)n)), 1.0f);
      }
      case 9: {  // constant-score clause over the caller's per-segment bitset
        int32_t slot = get<int32_t>();
        float score = get<float>();
        if (slots == nullptr) throw std::invalid_argument("lxl: bitset clause without bitsets");
        if (slot < 0) throw std::invalid_argument("lxl: bad bitset slot");
        return pool.make<BitsetQuery>(slot, score, slots);
      }
      case 10: {  // numeric range over the caller's per-segment doc-values columns
        int32_t slot = get<int32_t>();
        int64_t lo = get<int64_t>();
        int64_t hi = get<int64_t>();
        if (columns == nullptr) throw std::invalid_argument("lxl: column range without columns");
        if (slot < 0) throw std::invalid_argument("lxl: bad column slot");
        return pool.make<ColumnRangeQuery>(slot, lo, hi, columns);
      }
      case 16: {  // float/double range over the caller's per-segment doc-values columns
        int32_t slot = get<int32_t>();
        int32_t kind = get<int32_t>();
        int64_t lo = get<int64_t>();
        int64_t hi = get<int64_t>();
        if (columns == nullptr) throw std::invalid_argument("lxl: column range without columns");
        if (slot < 0) throw std::invalid_argument("lxl: bad column slot");
        if (kind != LXL_SORT_FLOAT_BITS && kind != LXL_SORT_DOUBLE_BITS) {
          throw std::invalid_argument("lxl: bad float/double range kind");
        }
        return pool.make<SortableColumnRangeQuery>(slot, kind, lo, hi, columns);
      }
      default:
        throw std::invalid_argument("lxl: unknown query node");
    }
  }

  // Overwrite the segment-local statistics with the caller's collection-wide ones
  // before any weight reads them.
  void inject(Query::Context& ctx) {
    for (auto& f : fields) {
      if (auto* cfi = ctx.getCachedFieldInfo(f.field)) cfi->fieldStats = f.stats;
    }
    for (auto& t : terms) {
      if (t.stats.docFreq < 0) continue;  // keep the statistics summed over the segments
      auto* cfi = ctx.getCachedFieldInfo(t.field);
      if (cfi == nullptr) continue;
      if (auto* cti = ctx.getCachedTerminfo(*cfi, t.term)) cti->termStats = t.stats;
    }
  }
};

// Query objects and the planning context for one execution against one segment.
struct Prepared {
  std::string bytes;  // query bytes; terms and fields point into this
  MemPool pool;
  std::unique_ptr<Query::Context> ctx;
  Query* query = nullptr;
  std::optional<BitDocSet> filter;

  Prepared(IndexReader& index, const uint8_t* q, int64_t len, SlotTable* slots = nullptr,
           ColumnTable* columns = nullptr)
      : bytes((const char*)q, (size_t)len) {
    QueryParser parser{bytes.data(), bytes.data() + bytes.size(), pool, slots, columns, {}, {}};
    parser.reader = &index;
    parser.header();
    query = parser.node();
    if (parser.p != parser.end) throw std::invalid_argument("lxl: trailing query bytes");
    ctx = std::make_unique<Query::Context>(pool, index);
    parser.inject(*ctx);
  }

  Prepared(lxl_reader* r, const uint8_t* q, int64_t len, const uint64_t* live, int32_t numLive)
      : Prepared(*r->index, q, len) {
    if (live != nullptr) {
      filter.emplace(FixedBitSet(const_cast<uint64_t*>(live), r->postings->maxDoc()), numLive);
    }
  }

  DocSet* filterSet() { return filter ? &*filter : nullptr; }

  Segment& segment(lxl_reader* r) { return r->index->segments()[0]; }

  Query::Weight* weight(int32_t flags) {
    auto* w = query->createWeight(*ctx, flags);
    if (w->needsPrepare()) throw std::invalid_argument("lxl: query needs a prepare pass");
    return w;
  }
};

Query::Scorer* pullScorer(MemPool& pool, Query::ScorerSupplier& supplier) {
  auto demand = Query::Demand::fromLeadCost(std::numeric_limits<int64_t>::max());
  return supplier.resolve(pool, supplier.makePlanContext(demand))->build(pool);
}

BulkScorer* bulkFor(MemPool& pool, Query::ScorerSupplier& supplier, Query::ExecutionUse use) {
  Query::ScorerSupplier::BulkScorerContext context;
  auto plan = supplier.planBulk(use, context);
  if (plan.available != Query::ScorerSupplier::BulkAnswer::YES || plan.hasConstantCount()) {
    if (plan.available == Query::ScorerSupplier::BulkAnswer::NO) {
      supplier.recordBulkPlanCommitment(use, context, plan);
    }
    return nullptr;
  }
  return supplier.buildBulk(pool, plan);
}

// The weight's exact count in `segment` without executing it (a range counted from its points, a
// field's docs with values), or -1: its count shortcut, resolved by a supplier where that is how
// it counts, as Luxir's own count planning does.
int64_t constantCountOf(Query::Weight& weight, IndexReader::Segment& segment, MemPool& pool) {
  auto count = QueryPrep::resolveCount(weight.countShortcut(segment, nullptr), [&](Query::Weight& resolver) {
    return resolver.scorerSupplier(pool, segment);
  });
  return count ? *count : -1;
}

}  // namespace

// The matches the calling thread's last exec window handed out, for the doc values of the same
// segment (lxl_exec_hint, lxl_numeric_gather): a collector reading a column per match then gets a
// window's values in one call. Values belong to the segment, not the query, so a stale window is
// only a missed hint.
struct HitWindow {
  const lxl_reader* store = nullptr;
  std::vector<int32_t> docs;
};
static thread_local HitWindow hitWindow;
static std::atomic<int64_t> gathers{0};

struct lxl_exec;
static void publishHits(const lxl_exec* e, const int32_t* docs, int32_t n);

struct lxl_exec {
  const lxl_reader* hintStore = nullptr;  // the segment's doc values, to publish windows for
  Prepared prepared;
  Query::ScorerSupplier* supplier = nullptr;
  BulkScorer* bulk = nullptr;
  Query::Scorer* scorer = nullptr;  // pull fallback
  bool scores;

  lxl_exec(lxl_reader* r, const uint8_t* q, int64_t len, int32_t flags, const uint64_t* live,
           int32_t numLive)
      : prepared(r, q, len, live, numLive), scores((flags & LXL_EXEC_SCORES) != 0) {
    auto* w = prepared.weight(scores ? Query::NEED_SCORES | Query::ALLOW_PRUNING : 0);
    supplier = w->scorerSupplier(prepared.pool, prepared.segment(r));
    if (supplier == nullptr) return;  // nothing in this segment
    bulk = bulkFor(prepared.pool, *supplier,
                   scores ? Query::ExecutionUse::SCORED_WINDOWS : Query::ExecutionUse::MATCH_WINDOWS);
    if (bulk == nullptr) {
      scorer = pullScorer(prepared.pool, *supplier);
      if (scorer == nullptr) supplier = nullptr;  // nothing can match
    }
  }
};

extern "C" {

lxl_exec* lxl_exec_new(lxl_reader* r, const uint8_t* query, int64_t query_len, int32_t flags,
                       const uint64_t* live, int32_t num_live) {
  return guardedPtr<lxl_exec>([&] { return new lxl_exec(r, query, query_len, flags, live, num_live); });
}

void lxl_exec_free(lxl_exec* e) { delete e; }

}  // extern "C"

static void publishHits(const lxl_exec* e, const int32_t* docs, int32_t n) {
  if (e->hintStore == nullptr) return;
  hitWindow.store = e->hintStore;
  hitWindow.docs.assign(docs, docs + n);
}

extern "C" {

int32_t lxl_exec_window(lxl_exec* e, int32_t min, int32_t max, float min_competitive,
                        int32_t* docs, float* scores, int32_t cap, int32_t* n) {
  return guarded([&]() -> int32_t {
    *n = 0;
    if (e->supplier == nullptr) return LXL_END;
    DocSet* filter = e->prepared.filterSet();
    if (e->bulk != nullptr) {
      ScoreWindow window;
      int32_t next = e->scores
          ? e->bulk->scoreNextWindow(window, filter, min, max, min_competitive)
          : e->bulk->matchNextWindow(window, filter, min, max);
      if (window.size > cap) return fail("lxl: window larger than buffer");
      std::memcpy(docs, window.docs.data(), sizeof(int32_t) * (size_t)window.size);
      if (e->scores) std::memcpy(scores, window.scores.data(), sizeof(float) * (size_t)window.size);
      *n = window.size;
      publishHits(e, docs, *n);
      return next == PostingsReader::END ? (int32_t)LXL_END : next;
    }
    auto* s = e->scorer;
    if (e->scores && min_competitive > std::numeric_limits<float>::lowest()) {
      s->setMinCompetitiveScore(min_competitive);
    }
    int32_t d = s->docId();
    if (d < min) d = s->advance(min);
    int32_t count = 0;
    while (d != PostingsReader::END && d < max && count < cap) {
      if (filter == nullptr || filter->get(d)) {
        docs[count] = d;
        if (e->scores) scores[count] = s->score();
        count++;
      }
      d = s->next();
    }
    *n = count;
    publishHits(e, docs, count);
    return d == PostingsReader::END ? (int32_t)LXL_END : d;
  });
}

void lxl_exec_hint(lxl_exec* e, lxl_reader* dv_store) { e->hintStore = dv_store; }

int32_t lxl_top_k(lxl_reader* r, const uint8_t* query, int64_t query_len, const uint64_t* live,
                  int32_t num_live, int32_t k, float theta, int32_t exact_count, int32_t* docs,
                  float* scores, int64_t* total_hits, uint64_t* match_bits) {
  return guarded([&]() -> int32_t {
    Prepared prepared(r, query, query_len, live, num_live);
    Segment& seg = prepared.segment(r);
    int32_t maxDoc = seg.maxDoc();
    DocSet* filter = prepared.filterSet();
    int64_t count = -1;

    // Exact count (and the match set) from a separate unscored pass, so the
    // ranking pass below can prune freely: Luxir's exact-count composition.
    if (exact_count || match_bits != nullptr) {
      count = 0;
      auto* w = prepared.weight(0);
      if (auto* supplier = w->scorerSupplier(prepared.pool, seg)) {
        auto use = match_bits != nullptr ? Query::ExecutionUse::MATCH_WINDOWS
                                         : Query::ExecutionUse::COUNT_WINDOWS;
        BulkScorer* bulk = bulkFor(prepared.pool, *supplier, use);
        if (bulk != nullptr && match_bits == nullptr) {
          count = countMatchesWindowed(bulk, filter, nullptr, maxDoc);
        } else if (bulk != nullptr) {
          int32_t cursor = 0;
          while (cursor != PostingsReader::END && cursor < maxDoc) {
            ScoreWindow window;
            int32_t next = bulk->matchNextWindow(window, filter, cursor, maxDoc);
            for (int32_t i = 0; i < window.size; i++) {
              int32_t d = window.docs[(size_t)i];
              match_bits[d >> 6] |= 1ULL << (d & 63);
            }
            count += window.size;
            if (next == PostingsReader::END) break;
            cursor = next;
          }
        } else {
          auto* s = pullScorer(prepared.pool, *supplier);  // null: nothing can match
          for (int32_t d = s ? s->next() : PostingsReader::END; d != PostingsReader::END; d = s->next()) {
            if (filter != nullptr && !filter->get(d)) continue;
            if (match_bits != nullptr) match_bits[d >> 6] |= 1ULL << (d & 63);
            count++;
          }
        }
      }
    }

    int32_t n = 0;
    int64_t ranked = 0;
    if (k > 0 && count != 0) {
      auto* w = prepared.weight(Query::NEED_SCORES | Query::ALLOW_PRUNING);
      if (auto* supplier = w->scorerSupplier(prepared.pool, seg)) {
        TopDocsCollector collector(k);
        MaxScoreAccumulator accumulator;
        if (theta > std::numeric_limits<float>::lowest()) accumulator.accumulate(theta);
        BulkScorer* bulk = bulkFor(prepared.pool, *supplier, Query::ExecutionUse::SCORED_WINDOWS);
        if (bulk != nullptr) {
          collectTopKWindowed(0, bulk, filter, collector, &accumulator, maxDoc, true);
        } else if (auto* s = pullScorer(prepared.pool, *supplier)) {
          collectTopK(0, s, filter, nullptr, collector, true, &accumulator);
        }
        ranked = collector.totalHits();
        for (auto& sd : collector.sort()) {
          docs[n] = sd.doc.docId();
          scores[n] = sd.score;
          n++;
        }
      }
    }
    *total_hits = count >= 0 ? count : ranked;
    return n;
  });
}

}  // extern "C"

// ---- one search over many segments ---------------------------------------------------------

struct lxl_multi {
  std::shared_ptr<RegionDir> dir;
  std::shared_ptr<IndexReader> index;
};

PointsReader* lxlPointsReader(lxl_points* p);

extern "C" {

lxl_multi* lxl_multi_new(int32_t n, lxl_reader* const* readers) {
  return guardedPtr<lxl_multi>([&] {
    // Each reader was written as segment 0. Give the combined view a distinct id per
    // segment and republish the same bytes under that id so one IndexReader can open them.
    auto dir = std::make_shared<RegionDir>();
    std::vector<std::shared_ptr<SegmentCore>> cores;
    cores.reserve((size_t)n);
    auto from = Postings::getIndexFileNamePrefix(SEG_ID, CREATOR_EPOCH);
    for (int32_t i = 0; i < n; i++) {
      if (readers[i] == nullptr || !readers[i]->core) continue;
      auto to = Postings::getIndexFileNamePrefix((uint64_t)cores.size(), CREATOR_EPOCH);
      std::vector<Directory::FileInfo> infos;
      readers[i]->dir.listFiles(infos);
      for (const auto& info : infos) {
        if (!info.name.starts_with(from)) continue;
        auto file = readers[i]->dir.openFile(info.name, {});
        if (!file) continue;
        auto hold = file->acquire({0, file->size()});
        auto body = hold.bytes();
        dir->add(to + info.name.substr(from.size()), body.data(), body.size());
      }
      auto renamed = SegmentCore::create(*dir, (uint64_t)cores.size(), CREATOR_EPOCH);
      if (!renamed) throw std::runtime_error("lxl: segment files missing");
      cores.push_back(std::move(renamed));
    }
    auto m = std::make_unique<lxl_multi>();
    m->dir = dir;
    m->index = openIndex(*dir, cores);
    return m.release();
  });
}

void lxl_multi_free(lxl_multi* m) { delete m; }

}  // extern "C"

namespace {

// True when every matching document receives the exact same score (e.g. a TermQuery on a
// DOCS-only, norm-free keyword field, or a conjunction/wrapper over uniform-scoring clauses).
// Allows lxl_multi_top_k Pass 2 to take only the first k matches in (segment, doc) order.
bool isUniformScoring(const Query* q, Query::Context& ctx) {
  if (q == nullptr) return true;
  switch (q->getKind()) {
    case QueryKind::ALL:
    case QueryKind::NONE:
    case QueryKind::CONSTANT_SCORE:
    case QueryKind::NUMERIC_PREDICATE:
    case QueryKind::TEST:  // BitsetQuery, ColumnRangeQuery, SortableColumnRangeQuery
      return true;
    case QueryKind::BOOST:
      return isUniformScoring(static_cast<const BoostQuery*>(q)->getChild(), ctx);
    case QueryKind::TERM: {
      auto* tq = static_cast<const TermQuery*>(q);
      auto* cfi = ctx.getCachedFieldInfo(tq->getField());
      if (cfi == nullptr) return true;
      for (size_t i = 0; i < cfi->segInfos.size(); i++) {
        if (const auto* info = cfi->segInfos.at(i)) {
          if (FieldType::hasFreqs(info->flags) || info->norms() != nullptr) return false;
        }
      }
      return true;
    }
    default:
      return false;
  }
}

// The per-call state of a search over a lxl_multi's segments: the bitsets and doc-values columns
// the query's slot and column-range clauses refer to, the prepared query, and each segment's live
// docs as its filter.
struct MultiCall {
  std::span<Segment> segments;
  size_t n;
  SlotTable slots;
  ColumnTable cols;
  std::optional<Prepared> prepared;
  std::vector<std::optional<BitDocSet>> filters;

  MultiCall(lxl_multi* m, const uint8_t* query, int64_t query_len, const uint64_t* const* live,
            const int32_t* num_live, int32_t num_slots, const uint64_t* const* slot_bits,
            const int32_t* slot_counts, int32_t num_cols, lxl_reader* const* col_stores,
            const char* const* col_names, lxl_points* const* col_points, const int64_t* col_offsets)
      : segments(m->index->segments()), n(segments.size()) {
    slots.numSegs = n;
    // Sized once: a BitDocSet cannot move.
    slots.sets = std::vector<std::optional<BitDocSet>>((size_t)std::max(0, num_slots) * n);
    for (int32_t sl = 0; sl < num_slots; sl++) {
      for (size_t i = 0; i < n; i++) {
        size_t at = (size_t)sl * n + i;
        if (slot_bits[at] == nullptr) continue;
        slots.sets[at].emplace(FixedBitSet(const_cast<uint64_t*>(slot_bits[at]), segments[i].maxDoc()), slot_counts[at]);
      }
    }
    cols.numSegs = n;
    cols.entries.resize((size_t)std::max(0, num_cols) * n);
    for (size_t at = 0; at < cols.entries.size(); at++) {
      if (col_stores[at] == nullptr) continue;
      cols.entries[at].store = col_stores[at]->postings.get();
      cols.entries[at].column = col_names[at];
      cols.entries[at].points = col_points[at] != nullptr ? lxlPointsReader(col_points[at]) : nullptr;
      cols.entries[at].pointsOffset = col_offsets[at];
    }
    prepared.emplace(*m->index, query, query_len, &slots, &cols);
    filters = std::vector<std::optional<BitDocSet>>(n);
    for (size_t i = 0; i < n; i++) {
      if (live[i] != nullptr) {
        filters[i].emplace(FixedBitSet(const_cast<uint64_t*>(live[i]), segments[i].maxDoc()), num_live[i]);
      }
    }
  }

  DocSet* filterOf(size_t i) { return filters[i] ? &*filters[i] : nullptr; }
};

}  // namespace

extern "C" {

int32_t lxl_multi_top_k(lxl_multi* m, const uint8_t* query, int64_t query_len,
                        const uint64_t* const* live, const int32_t* num_live, int32_t k,
                        int64_t count_limit, int32_t* segs, int32_t* docs, float* scores,
                        int64_t* total_hits, int32_t* count_exact,
                        uint64_t* const* match_bits, int32_t num_slots,
                        const uint64_t* const* slot_bits, const int32_t* slot_counts, int32_t num_cols,
                        lxl_reader* const* col_stores, const char* const* col_names,
                        lxl_points* const* col_points, const int64_t* col_offsets, int32_t* match_docs,
                        int32_t match_docs_cap, int32_t* seg_match_counts, int32_t* resume) {
  return guarded([&]() -> int32_t {
    MultiCall call(m, query, query_len, live, num_live, num_slots, slot_bits, slot_counts, num_cols, col_stores,
                   col_names, col_points, col_offsets);
    auto segments = call.segments;
    size_t n = call.n;
    Prepared& prepared = *call.prepared;
    auto filterOf = [&](size_t i) -> DocSet* { return call.filterOf(i); };

    int64_t count = -1;
    bool exact = true;
    // listing: the matches as segment-local docs in segment order, up to match_docs_cap; resuming:
    // bits after an overflow, for the listed docs and then on from where the listing stopped
    bool resuming = match_docs != nullptr && match_bits != nullptr;
    bool listing = match_docs != nullptr && !resuming;
    int32_t listed = 0;
    bool overflow = false;
    size_t startSeg = 0;
    int32_t startDoc = 0;
    if (match_bits != nullptr || listing) count_limit = -1;

    // Exact-count PhraseQuery: Pass 1 must verify positions for every candidate anyway, so
    // scoring the verified matches in one unpruned pass avoids decoding positions twice.
    if (count_limit < 0 && k > 0 && match_bits == nullptr && !listing && !resuming
        && prepared.query->getKind() == QueryKind::PHRASE) {
      auto* w = prepared.weight(Query::NEED_SCORES);
      TopDocsCollector collector(k);
      for (size_t i = 0; i < n; i++) {
        if (live[i] != nullptr && num_live[i] == 0) continue;
        Segment& seg = segments[i];
        auto* supplier = w->scorerSupplier(prepared.pool, seg);
        if (supplier == nullptr) continue;
        DocSet* filter = filterOf(i);
        BulkScorer* bulk = bulkFor(prepared.pool, *supplier, Query::ExecutionUse::SCORED_WINDOWS);
        if (bulk != nullptr) {
          collectTopKWindowed((int32_t)i, bulk, filter, collector, nullptr, seg.maxDoc(), false);
        } else if (auto* s = pullScorer(prepared.pool, *supplier)) {
          collectTopK((int32_t)i, s, filter, nullptr, collector, false, nullptr);
        }
      }
      int32_t got = 0;
      for (auto& sd : collector.sort()) {
        segs[got] = sd.doc.segment();
        docs[got] = sd.doc.docId();
        scores[got] = sd.score;
        got++;
      }
      *total_hits = collector.totalHits();
      *count_exact = 1;
      return got;
    }

    Query::Weight* scoredWeight = nullptr;
    bool uniformConst = false;
    if (k > 0 && count_limit != 0 && match_bits == nullptr && !listing && !resuming) {
      scoredWeight = prepared.weight(Query::NEED_SCORES | Query::ALLOW_PRUNING);
      uniformConst = scoredWeight->isConstantScoring() || isUniformScoring(prepared.query, *prepared.ctx);
    }
    std::vector<int64_t> segCounts(n, -1);
    int32_t captured = 0;
    bool missedCapture = false;

    if (count_limit != 0) {
      count = 0;
      auto* w = prepared.weight(0);
      if (resuming) {
        startSeg = (size_t)resume[0];
        startDoc = resume[1];
        for (size_t i = 0, at = 0; i < n; at += (size_t)seg_match_counts[i], i++) {
          for (int32_t j = 0; j < seg_match_counts[i]; j++) {
            int32_t d = match_docs[at + (size_t)j];
            match_bits[i][d >> 6] |= 1ULL << (d & 63);
          }
          count += seg_match_counts[i];
        }
      }
      for (size_t i = startSeg; i < n; i++) {
        if (count_limit > 0 && count >= count_limit) {
          exact = false;
          break;
        }
        if (live[i] != nullptr && num_live[i] == 0) {
          segCounts[i] = 0;
          continue;
        }
        Segment& seg = segments[i];
        auto* supplier = w->scorerSupplier(prepared.pool, seg);
        if (supplier == nullptr) {
          segCounts[i] = 0;
          continue;
        }
        uint64_t* bits = match_bits != nullptr ? match_bits[i] : nullptr;
        DocSet* filter = filterOf(i);
        bool collect = bits != nullptr || listing;
        int64_t segStartCount = count;
        auto add = [&](int32_t d) {
          if (bits != nullptr) bits[d >> 6] |= 1ULL << (d & 63);
          if (listing) {
            if (listed == match_docs_cap) {
              overflow = true;
              resume[0] = (int32_t)i;
              resume[1] = d;
              return;
            }
            match_docs[listed++] = d;
            seg_match_counts[i]++;
          }
        };
        auto use = collect ? Query::ExecutionUse::MATCH_WINDOWS : Query::ExecutionUse::COUNT_WINDOWS;
        if (!collect && filter == nullptr) {
          int64_t constant = constantCountOf(*w, seg, prepared.pool);
          if (constant >= 0) {
            segCounts[i] = constant;
            count += constant;
            if (uniformConst && constant > 0 && captured < k) missedCapture = true;
            continue;
          }
        }
        BulkScorer* bulk = bulkFor(prepared.pool, *supplier, use);
        if (bulk != nullptr && !collect) {
          int32_t cursor = 0;
          if (uniformConst && !missedCapture && captured < k && bulk->supportsMatchWindows()) {
            while (cursor != PostingsReader::END && cursor < seg.maxDoc() && captured < k) {
              ScoreWindow window;
              int32_t next = bulk->matchNextWindow(window, filter, cursor, seg.maxDoc());
              for (int32_t j = 0; j < window.size && captured < k; j++) {
                segs[captured] = (int32_t)i;
                docs[captured] = window.docs[(size_t)j];
                captured++;
              }
              count += window.size;
              if (next == PostingsReader::END || (count_limit > 0 && count >= count_limit)) {
                cursor = PostingsReader::END;
                break;
              }
              cursor = next;
            }
          }
          if (cursor != PostingsReader::END && cursor < seg.maxDoc()
              && (count_limit < 0 || count < count_limit)) {
            if (count_limit < 0 && cursor == 0) {
              count += countMatchesWindowed(bulk, filter, nullptr, seg.maxDoc());
            } else {
              while (cursor != PostingsReader::END && cursor < seg.maxDoc()) {
                int32_t next = bulk->countNextWindow(count, nullptr, filter, cursor, seg.maxDoc());
                if ((count_limit > 0 && count >= count_limit) || next == PostingsReader::END) break;
                cursor = next;
              }
            }
          }
          segCounts[i] = count - segStartCount;
          if (uniformConst && segCounts[i] > 0 && captured < k && !bulk->supportsMatchWindows()) {
            missedCapture = true;
          }
        } else if (bulk != nullptr) {
          int32_t cursor = i == startSeg ? startDoc : 0;
          while (cursor != PostingsReader::END && cursor < seg.maxDoc()) {
            ScoreWindow window;
            int32_t next = bulk->matchNextWindow(window, filter, cursor, seg.maxDoc());
            for (int32_t j = 0; j < window.size && !overflow; j++) add(window.docs[(size_t)j]);
            count += window.size;
            if (overflow || next == PostingsReader::END) break;
            cursor = next;
          }
          segCounts[i] = count - segStartCount;
        } else if (auto* s = pullScorer(prepared.pool, *supplier)) {
          int32_t first = i == startSeg && startDoc > 0 ? s->advance(startDoc) : s->next();
          for (int32_t d = first; d != PostingsReader::END; d = s->next()) {
            if (filter != nullptr && !filter->get(d)) continue;
            if (collect) add(d);
            if (uniformConst && !missedCapture && captured < k) {
              segs[captured] = (int32_t)i;
              docs[captured] = d;
              captured++;
            }
            if (overflow || ++count == count_limit) break;
          }
          segCounts[i] = count - segStartCount;
        } else {
          segCounts[i] = 0;
        }
        if (overflow) return LXL_MATCHES_OVERFLOW;  // the caller resumes with bits
      }
    }

    int32_t got = 0;
    int64_t ranked = 0;
    bool rankedFromBits = false;
    if (uniformConst && !missedCapture && count > 0 && captured == std::min<int64_t>(k, count)) {
      float score = 0;
      if (auto c = scoredWeight->constantContribution(); c.has_value()) {
        score = *c;
      } else {
        Segment& seg = segments[(size_t)segs[0]];
        auto* supplier = scoredWeight->scorerSupplier(prepared.pool, seg);
        auto* s = supplier == nullptr ? nullptr
            : supplier->resolve(prepared.pool, supplier->makePlanContext(Query::Demand::fromLeadCost(1)))
                  ->build(prepared.pool);
        if (s == nullptr || s->advance(docs[0]) != docs[0]) throw std::logic_error("lxl: counted match not found");
        score = s->score();
      }
      for (int32_t j = 0; j < captured; j++) scores[j] = score;
      got = captured;
      rankedFromBits = true;
    }
    if (!rankedFromBits && k > 0 && count > 0 && (match_bits != nullptr || listing)) {
      // A constant-score query's top k are its first k matches by (segment, doc), the order
      // TopDocsCollector breaks score ties in: read them from the counting pass's bits instead
      // of running the query again. One scorer, planned for a single doc, supplies the score.
      auto* w = scoredWeight != nullptr ? scoredWeight : prepared.weight(Query::NEED_SCORES | Query::ALLOW_PRUNING);
      if (w->isConstantScoring() || isUniformScoring(prepared.query, *prepared.ctx)) {
        float score = 0;
        bool scored = false;
        auto take = [&](size_t i, int32_t d) {
          if (!scored) {
            if (auto c = w->constantContribution(); c.has_value()) {
              score = *c;
              scored = true;
            } else {
              Segment& seg = segments[i];
              auto* supplier = w->scorerSupplier(prepared.pool, seg);
              auto* s = supplier == nullptr ? nullptr
                  : supplier->resolve(prepared.pool, supplier->makePlanContext(Query::Demand::fromLeadCost(1)))
                        ->build(prepared.pool);
              if (s == nullptr || s->advance(d) != d) throw std::logic_error("lxl: counted match not found");
              score = s->score();
              scored = true;
            }
          }
          segs[got] = (int32_t)i;
          docs[got] = d;
          scores[got] = score;
          got++;
        };
        if (listing) {
          for (size_t i = 0, at = 0; i < n && got < k; at += (size_t)seg_match_counts[i], i++) {
            for (int32_t j = 0; j < seg_match_counts[i] && got < k; j++) take(i, match_docs[at + (size_t)j]);
          }
        } else {
          for (size_t i = 0; i < n && got < k; i++) {
            if (match_bits[i] == nullptr) continue;
            size_t words = ((size_t)segments[i].maxDoc() + 63) / 64;
            for (size_t wi = 0; wi < words && got < k; wi++) {
              for (uint64_t word = match_bits[i][wi]; word != 0 && got < k; word &= word - 1) {
                take(i, (int32_t)(wi * 64 + (size_t)std::countr_zero(word)));
              }
            }
          }
        }
        rankedFromBits = true;
      }
    }
    if (!rankedFromBits && k > 0 && count != 0) {
      auto* w = scoredWeight != nullptr ? scoredWeight : prepared.weight(Query::NEED_SCORES | Query::ALLOW_PRUNING);
      if (count > 0 && (w->isConstantScoring() || isUniformScoring(prepared.query, *prepared.ctx))) {
        // Every match scores identically; top k are the first k matches in (segment, doc) order.
        for (size_t i = 0; i < n && got < k; i++) {
          if (segCounts[i] == 0) continue;
          if (live[i] != nullptr && num_live[i] == 0) continue;
          Segment& seg = segments[i];
          auto* supplier = w->scorerSupplier(prepared.pool, seg);
          if (supplier == nullptr) continue;
          DocSet* filter = filterOf(i);
          auto* s = pullScorer(prepared.pool, *supplier);
          if (s == nullptr) continue;
          for (int32_t d = s->next(); d != PostingsReader::END && got < k; d = s->next()) {
            if (filter != nullptr && !filter->get(d)) continue;
            segs[got] = (int32_t)i;
            docs[got] = d;
            scores[got] = s->score();
            got++;
          }
        }
      } else {
        TopDocsCollector collector(k);
        MaxScoreAccumulator accumulator;
        for (size_t i = 0; i < n; i++) {
          if (live[i] != nullptr && num_live[i] == 0) continue;
          Segment& seg = segments[i];
          auto* supplier = w->scorerSupplier(prepared.pool, seg);
          if (supplier == nullptr) continue;
          DocSet* filter = filterOf(i);
          BulkScorer* bulk = bulkFor(prepared.pool, *supplier, Query::ExecutionUse::SCORED_WINDOWS);
          if (bulk != nullptr) {
            collectTopKWindowed((int32_t)i, bulk, filter, collector, &accumulator, seg.maxDoc(), true);
          } else if (auto* s = pullScorer(prepared.pool, *supplier)) {
            collectTopK((int32_t)i, s, filter, nullptr, collector, true, &accumulator);
          }
        }
        ranked = collector.totalHits();
        for (auto& sd : collector.sort()) {
          segs[got] = sd.doc.segment();
          docs[got] = sd.doc.docId();
          scores[got] = sd.score;
          got++;
        }
      }
    }
    if (count >= 0 && count_limit > 0 && count >= count_limit) exact = false;
    *total_hits = count >= 0 ? count : ranked;
    *count_exact = count >= 0 ? (exact ? 1 : 0) : 0;
    return got;
  });
}

}  // extern "C"

// ---- native analysis ------------------------------------------------------------------------

struct lxl_analyzer {
  std::shared_ptr<const Analyzer> analyzer;
  std::unique_ptr<TokenChain> chain;
  std::string value;
  PackedTerm::TermBuffer scratch;
  bool active = false;
};

extern "C" {

lxl_analyzer* lxl_analyzer_new(const char* json, int32_t len) {
  return guardedPtr<lxl_analyzer>([&] {
    std::pmr::monotonic_buffer_resource arena;
    api::AnalyzerDef def;
    if (!api::read_json(def, std::string_view(json, (size_t)len), arena)) {
      throw std::invalid_argument("lxl: invalid analyzer JSON");
    }
    auto a = std::make_unique<lxl_analyzer>();
    a->analyzer = Analyzer::compile(def);
    a->chain = a->analyzer->createChain();
    return a.release();
  });
}

void lxl_analyzer_free(lxl_analyzer* a) { delete a; }

int32_t lxl_analyze_start(lxl_analyzer* a, const uint8_t* text, int32_t len) {
  return guarded([&] {
    a->value.assign((const char*)text, (size_t)len);
    a->chain->setValue(a->value);  // through the chain: it applies any character filters
    a->chain->reset();
    a->active = true;
    return 0;
  });
}

int32_t lxl_analyze_next(lxl_analyzer* a, uint8_t* terms, int32_t* meta, int32_t max_tokens) {
  return guarded([&] {
    if (!a->active) return 0;
    TokenStream& tail = *a->chain->tail;
    Token& tok = a->chain->getToken();
    int32_t n = 0;
    size_t used = 0;
    while (n < max_tokens) {
      if (!tail.incrementToken()) {
        a->active = false;
        break;
      }
      // the indexer's default long-term policy (FieldType::longTerms)
      auto term = PackedTerm::fitTerm(TermPolicy::HASH128, tok.text, a->scratch);
      std::memcpy(terms + used, term->data(), term->size());
      used += term->size();
      meta[4 * n] = (int32_t)term->size();
      meta[4 * n + 1] = tok.positionIncrement;
      meta[4 * n + 2] = tok.startOffset;
      meta[4 * n + 3] = tok.endOffset;
      n++;
    }
    return n;
  });
}

int32_t lxl_normalize(lxl_analyzer* a, const uint8_t* text, int32_t len, uint8_t* out, int32_t out_cap) {
  return guarded([&] {
    std::string term((const char*)text, (size_t)len);
    a->chain->normalizeTerm(term);
    if ((int32_t)term.size() > out_cap) return fail("lxl: normalized term too long");
    std::memcpy(out, term.data(), term.size());
    return (int32_t)term.size();
  });
}

}  // extern "C"

// ---- native merge of one text field --------------------------------------------------------

extern "C" {

int32_t lxl_writer_merge_field(lxl_writer* w, const char* name, int32_t name_len, int32_t n,
                               lxl_reader* const* sources, const int32_t* const* doc_maps) {
  return guarded([&]() -> int32_t {
    if (w->tw) return fail("lxl: previous field not ended");
    std::string_view field(name, (size_t)name_len);
    struct Source {
      MemPool pool;
      const DecodedFieldRecord* info = nullptr;
      std::unique_ptr<TermsEnum> te;
      const int32_t* map = nullptr;
      bool live = false;
    };
    std::vector<std::unique_ptr<Source>> src;
    for (int32_t i = 0; i < n; i++) {
      auto s = std::make_unique<Source>();
      s->map = doc_maps[i];
      if (sources[i] == nullptr) {  // a source without Luxir postings: no terms in this field
        src.push_back(std::move(s));
        continue;
      }
      if (auto found = findField(*sources[i]->postings, field)) {
        s->info = found;
        s->te = std::make_unique<TermsEnum>(s->pool, *sources[i]->postings, *s->info);
      }
      src.push_back(std::move(s));
    }

    bool docsOnly = false;  // a native string field: docs-only postings, no norms
    for (auto& s : src) {
      if (s->te && !FieldType::hasPositions(s->info->flags)) docsOnly = true;
    }
    if (docsOnly) {
      auto& fi = w->pw->addField(SpaceOrdinal::ROOT, field);
      fi.header.type = FieldType::STRING;
      fi.header.flags = FieldType::INDEX_DOCS;
      int32_t maxDoc = w->pw->getMaxDoc(SpaceOrdinal::ROOT);
      std::vector<uint64_t> withPostings((size_t)(maxDoc + 63) / 64);
      TextWriter tw(*w->pw);
      tw.startField(SpaceOrdinal::ROOT, fi);
      for (auto& s : src) s->live = s->te && s->te->nextTerm();
      std::string term;
      std::array<char, PackedTerm::MAX_BYTES> buf;
      for (;;) {
        int32_t lowest = -1;
        for (int32_t i = 0; i < n; i++) {
          if (!src[i]->live) continue;
          if (lowest < 0 || std::string_view(src[i]->te->term()) < std::string_view(src[lowest]->te->term())) lowest = i;
        }
        if (lowest < 0) break;
        term.assign(std::string_view(src[lowest]->te->term()));
        std::optional<PackedTerm> started;  // packed in buf
        int32_t last = -1;
        for (int32_t i = 0; i < n; i++) {
          auto& s = *src[i];
          if (!s.live || std::string_view(s.te->term()) != term) continue;
          auto state = s.te->postingsState();
          state.termImpactFrontier = {};
          // a term in one doc keeps it in the term dictionary (pulsed): no postings to decode
          bool pulsed = state.docsStart == state.docsEnd;
          std::optional<DocsFreqEnum> docs;
          if (!pulsed) docs.emplace(state);
          for (int32_t d = pulsed ? state.pulsedDoc : docs->nextDoc(); d != PostingsReader::END;
               d = pulsed ? PostingsReader::END : docs->nextDoc()) {
            int32_t nd = s.map[d];
            if (nd < 0) continue;
            if (nd <= last) return fail("lxl: doc maps must increase across sources");
            if (!started) {
              started = packTerm(buf, term);
              tw.startTerm(*started);
            }
            tw.addDoc(nd, 1);
            last = nd;
            withPostings[(size_t)nd >> 6] |= 1ULL << (nd & 63);
          }
          s.live = s.te->nextTerm();
        }
        if (started) tw.endTerm(*started);
      }
      auto terms = tw.endField();
      int32_t docCount = 0;
      for (uint64_t word : withPostings) docCount += (int32_t)std::popcount(word);
      if (docCount > 0) {
        fi.setPostings(std::move(terms));
        auto& pool = MemPool::threadLocal();
        fi.setPresence(PresenceWriter::write(pool, *w->pw, SpaceOrdinal::ROOT, docCount, [&](auto&& accept) {
          for (int32_t d = 0; d < maxDoc; d++) {
            if (withPostings[(size_t)d >> 6] & (1ULL << (d & 63))) accept(d);
          }
        }));
      }
      return docCount;
    }

    // merged norms, in merged doc order
    std::vector<int32_t> normDocs;
    std::vector<uint8_t> normValues;
    for (int32_t i = 0; i < n; i++) {
      if (!src[i]->te || src[i]->info->norms() == nullptr) continue;
      NormsReader norms(*sources[i]->postings, *src[i]->info);
      NormsReader::Iterator it(norms);
      for (int32_t d = it.next(); d != NormsReader::ENDDOC; d = it.next()) {
        int32_t nd = src[i]->map[d];
        if (nd < 0) continue;
        if (!normDocs.empty() && nd <= normDocs.back()) return fail("lxl: doc maps must increase across sources");
        normDocs.push_back(nd);
        normValues.push_back(it.value());
      }
    }

    auto& fi = w->pw->addField(SpaceOrdinal::ROOT, schemaName(field));  // as native flush names it
    fi.header.type = FieldType::TEXT;
    fi.header.flags = FieldType::INDEX_DOCS_FREQS_POSITIONS;
    w->fi = &fi;
    prepareNorms(*w, normDocs.data(), normValues.data(), (int32_t)normDocs.size());
    int64_t docCount = 0;  // docs with postings (norms may also cover docs with no tokens)
    {
      TextWriter tw(*w->pw);
      tw.startField(SpaceOrdinal::ROOT, fi);
      tw.setNorms(w->prepared.textView());
      // k-way merge of the sources' term dictionaries (unsigned byte order)
      for (auto& s : src) s->live = s->te && s->te->nextTerm();
      std::string term;
      std::array<char, PackedTerm::MAX_BYTES> buf;
      std::vector<uint64_t> withPostings((size_t)(w->pw->getMaxDoc(SpaceOrdinal::ROOT) + 63) / 64);
      for (;;) {
        int32_t lowest = -1;
        for (int32_t i = 0; i < n; i++) {
          if (!src[i]->live) continue;
          if (lowest < 0 || std::string_view(src[i]->te->term()) < std::string_view(src[lowest]->te->term())) lowest = i;
        }
        if (lowest < 0) break;
        term.assign(std::string_view(src[lowest]->te->term()));
        bool started = false;
        for (int32_t i = 0; i < n; i++) {
          auto& s = *src[i];
          if (!s.live || std::string_view(s.te->term()) != term) continue;
          auto state = s.te->postingsState();
          state.termImpactFrontier = {};
          if (state.docsStart == state.docsEnd) {
            // one doc and one position, kept in the term dictionary (pulsed): no postings to
            // decode (most terms of a large text field, such as names)
            int32_t nd = s.map[state.pulsedDoc];
            if (nd >= 0) {
              if (!started) {
                tw.startTerm(packTerm(buf, term));
                started = true;
              }
              tw.startDoc(nd);
              withPostings[(size_t)nd >> 6] |= 1ULL << (nd & 63);
              tw.addPositionDelta(state.pulsedPos);  // the position + 1: its delta from -1
              tw.endDoc(nd);
            }
            s.live = s.te->nextTerm();
            continue;
          }
          DocsPosEnum docs(state);
          PosEnum pos(docs);
          for (int32_t d = docs.nextDoc(); d != PostingsReader::END; d = docs.nextDoc()) {
            int32_t nd = s.map[d];
            if (nd < 0) continue;
            if (!started) {
              tw.startTerm(packTerm(buf, term));
              started = true;
            }
            tw.startDoc(nd);
            withPostings[(size_t)nd >> 6] |= 1ULL << (nd & 63);
            pos.startPositions();
            int32_t prev = -1;
            for (int32_t k = 0, tf = docs.termFreq(); k < tf; k++) {
              int32_t p = pos.nextPosition();
              tw.addPositionDelta(p - prev);
              prev = p;
            }
            tw.endDoc(nd);
          }
          s.live = s.te->nextTerm();
        }
        if (started) tw.endTerm(packTerm(buf, term));
      }
      auto terms = tw.endField();
      for (uint64_t word : withPostings) docCount += std::popcount(word);
      if (w->prepared.presence.docsWithField > 0) {
        fi.setPostings(std::move(terms));
        fi.setPresence(w->prepared.presence);
        if (auto norms = writeNorms(*w)) fi.setNorms(*norms);
      }
    }
    w->fi = nullptr;
    return (int32_t)docCount;
  });
}

}  // extern "C"

// ---- stored values, numeric columns and points -----------------------------------------------

namespace {

int32_t putVint(uint8_t* out, uint64_t v) {
  int32_t n = 0;
  while (v >= 0x80) {
    out[n++] = (uint8_t)(v | 0x80);
    v >>= 7;
  }
  out[n++] = (uint8_t)v;
  return n;
}


}  // namespace

namespace {


void writeNumeric(lxl_writer* w, std::string_view name, int32_t num_docs, const int32_t* docs,
                  const int32_t* counts, const int64_t* values) {
  if (num_docs <= 0) return;
  bool multi = counts != nullptr;
  auto& fi = w->pw->addField(SpaceOrdinal::ROOT, name);
  fi.header.type = FieldType::INT;
  fi.header.flags = multi ? FieldType::MULTI_VALUED : 0;
  int32_t maxDoc = w->pw->getMaxDoc(SpaceOrdinal::ROOT);
  auto out = w->pw->getOutputStream();
  IntColWriter col(*out, IntColWriter::writesValueSketch(fi.header.type, multi));
  int64_t nv = 0;
  if (!multi) {
    for (int32_t i = 0; i < num_docs; i++) col.addInt64(values[i]);
    nv = num_docs;
  } else {
    for (int32_t i = 0; i < num_docs; i++) {
      if (counts[i] <= 0) throw std::invalid_argument("lxl: a doc without values");
      for (int32_t k = 0; k < counts[i]; k++) col.addInt64(values[nv++]);
    }
  }
  auto written = col.finish(*w->pw, std::move(out));
  if (!written.bounds.empty()) fi.setBounds(written.bounds);
  for (int32_t i = 0; i < num_docs; i++) {
    if (docs[i] < 0 || docs[i] >= maxDoc || (i > 0 && docs[i] <= docs[i - 1])) {
      throw std::invalid_argument("lxl: numeric docs must ascend within the segment");
    }
  }
  auto& pool = MemPool::threadLocal();
  auto presence = PresenceWriter::write(pool, *w->pw, SpaceOrdinal::ROOT, num_docs,
      [&](auto&& accept) { for (int32_t i = 0; i < num_docs; i++) accept(docs[i]); });
  field_parts::Slice endRanks;
  if (multi) {
    auto guard = pool.rewindScopeGuard();
    auto endsOut = w->pw->getOutputStream();
    MonoWriter ends(pool, *endsOut);
    int64_t end = 0;
    for (int32_t i = 0; i < num_docs; i++) ends.addInt64(end += counts[i]);
    endRanks = ends.finish(*w->pw, std::move(endsOut));
  }
  fi.setColumn(WrittenColumn{written.column, written.numValues, presence, endRanks, {}, {}});
}

struct PointRec {
  int64_t value;
  int32_t docid;
};

void writePoints(lxl_writer* w, std::string_view name, std::vector<PointRec>& pts) {
  if (pts.empty()) return;
  sortPointsByValueDocid(std::span<PointRec>(pts));
  int32_t maxDoc = w->pw->getMaxDoc(SpaceOrdinal::ROOT);
  std::vector<std::pair<int32_t, int64_t>> byDoc;
  byDoc.reserve(pts.size());
  for (const auto& p : pts) {
    if (p.docid < 0 || p.docid >= maxDoc) throw std::invalid_argument("lxl: point doc outside the segment");
    byDoc.push_back({p.docid, p.value});
  }
  std::stable_sort(byDoc.begin(), byDoc.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  bool multi = false;
  int32_t docsWithField = 0;
  int32_t prev = -1;
  int32_t run = 0;
  for (const auto& [doc, value] : byDoc) {
    unused(value);
    if (doc != prev) {
      docsWithField++;
      prev = doc;
      run = 1;
    } else if (++run > 1) {
      multi = true;
    }
  }
  auto& fi = w->pw->addField(SpaceOrdinal::ROOT, name);
  fi.header.type = FieldType::INT;
  fi.header.flags = FieldType::INDEX_RANGE | (multi ? FieldType::MULTI_VALUED : 0);
  auto out = w->pw->getOutputStream();
  IntColWriter col(*out, IntColWriter::writesValueSketch(fi.header.type, multi));
  for (const auto& [doc, value] : byDoc) {
    unused(doc);
    col.addInt64(value);
  }
  auto written = col.finish(*w->pw, std::move(out));
  if (!written.bounds.empty()) fi.setBounds(written.bounds);
  auto pointsOut = w->pw->getOutputStream();
  PointsWriter points(*pointsOut, PointsWriter::Options{});
  for (const auto& p : pts) points.addPoint(p.value, p.docid);
  fi.setPoints(points.finish(*w->pw, std::move(pointsOut)));
  auto& pool = MemPool::threadLocal();
  auto presence = PresenceWriter::write(pool, *w->pw, SpaceOrdinal::ROOT, docsWithField, [&](auto&& accept) {
    int32_t last = -1;
    for (const auto& [doc, value] : byDoc) {
      unused(value);
      if (doc != last) {
        accept(doc);
        last = doc;
      }
    }
  });
  field_parts::Slice endRanks;
  if (multi) {
    auto guard = pool.rewindScopeGuard();
    auto endsOut = w->pw->getOutputStream();
    MonoWriter ends(pool, *endsOut);
    int64_t end = 0;
    int32_t last = -1;
    int32_t count = 0;
    auto flush = [&] {
      if (count) ends.addInt64(end);
    };
    for (const auto& [doc, value] : byDoc) {
      unused(value);
      if (doc != last) {
        flush();
        last = doc;
        count = 0;
      }
      count++;
      end++;
    }
    flush();
    endRanks = ends.finish(*w->pw, std::move(endsOut));
  }
  fi.setColumn(WrittenColumn{written.column, written.numValues, presence, endRanks, {}, {}});
}

// A dictionary: entries are bytes [offsets[i] - offsets[0], offsets[i+1] - offsets[0]).
// Stored as a string column so the catalog can carry the byte payload and its end offsets.
void writeDict(lxl_writer* w, std::string_view name, int64_t n, const char* bytes, const int64_t* offsets) {
  if (n <= 0) return;
  int32_t maxDoc = w->pw->getMaxDoc(SpaceOrdinal::ROOT);
  if (maxDoc <= 0) throw std::invalid_argument("lxl: dictionary written before any documents");
  auto& fi = w->pw->addField(SpaceOrdinal::ROOT, name);
  fi.header.type = FieldType::STRING;
  fi.header.flags = n == 1 ? 0 : FieldType::MULTI_VALUED;
  auto valuesOut = w->pw->getOutputStream();
  valuesOut->write(bytes + offsets[0], (size_t)(offsets[n] - offsets[0]));
  auto values = w->pw->finishStream(std::move(valuesOut));
  auto& pool = MemPool::threadLocal();
  auto guard = pool.rewindScopeGuard();
  auto endsOut = w->pw->getOutputStream();
  MonoWriter ends(pool, *endsOut);
  for (int64_t i = 1; i <= n; i++) {
    if (offsets[i] < offsets[i - 1]) throw std::invalid_argument("lxl: dictionary offsets must not decrease");
    ends.addInt64(offsets[i] - offsets[0]);
  }
  auto endOffsets = ends.finish(*w->pw, std::move(endsOut));
  field_parts::Slice endRanks;
  if (n != 1) {
    auto ranksOut = w->pw->getOutputStream();
    MonoWriter ranks(pool, *ranksOut);
    ranks.addInt64(n);
    endRanks = ranks.finish(*w->pw, std::move(ranksOut));
  }
  auto presence = PresenceWriter::write(pool, *w->pw, SpaceOrdinal::ROOT, 1,
      [&](auto&& accept) { accept(0); });
  field_parts::BytesColumn column{values, endOffsets};
  fi.setColumn(WrittenColumn{column, n, presence, endRanks, {}, {}});
}

// The merged doc of source doc d (-1: deleted).
inline int32_t mapDoc(const int32_t* map, int32_t base, int32_t d) {
  return map == nullptr ? base + d : map[d];
}

// A source column's docs and values, remapped (ords through ordMap when given) and appended.
void appendColumn(PostingsReader& pr, const DecodedFieldRecord& info, const int32_t* map, int32_t base,
                  const int64_t* ordMap, bool multiOut, std::vector<int32_t>& docs,
                  std::vector<int32_t>& counts, std::vector<int64_t>& values) {
  IntColReader col(pr, info);
  IntColReader::Iterator it(col);
  bool multi = col.multiValued();
  for (int32_t d = it.next(); d != IntColReader::ENDDOC; d = it.next()) {
    int32_t nd = mapDoc(map, base, d);
    if (nd < 0) continue;
    if (!docs.empty() && nd <= docs.back()) throw std::invalid_argument("lxl: doc maps must increase across sources");
    if (!multi) {
      int64_t v = it.value();
      values.push_back(ordMap ? ordMap[v] : v);
      if (multiOut) counts.push_back(1);
    } else {
      if (!multiOut) throw std::invalid_argument("lxl: multi-valued source for a single-valued column");
      auto [start, end] = col.getStartEndValueRank(it.rank());
      for (int64_t r = start; r < end; r++) {
        int64_t v = it.values().valueAt(r);
        values.push_back(ordMap ? ordMap[v] : v);
      }
      counts.push_back((int32_t)(end - start));
    }
    docs.push_back(nd);
  }
}

struct DictView {
  const char* bytes = nullptr;
  int64_t count = 0;
  std::unique_ptr<MonoReader> ends;

  std::string_view term(int64_t ord) const {
    auto [start, end] = ends->valuesAt(ord);
    return {bytes + start, (size_t)(end - start)};
  }
};

std::optional<DictView> openDict(PostingsReader& pr, std::string_view name) {
  auto info = findField(pr, name);
  if (!info) return std::nullopt;
  const auto* column = info->bytesColumn();
  if (!column || !column->endOffsets) return std::nullopt;
  DictView d;
  d.count = info->numValues;
  d.bytes = pr.core().slice(column->values).data();
  d.ends = std::make_unique<MonoReader>(pr.core(), column->endOffsets, info->numValues, info->name);
  return d;
}

}  // namespace

struct lxl_stored {
  std::unique_ptr<StoredFieldsReader> sf;
  std::vector<int32_t> ids;  // segment-local stored field -> caller's field id
};

struct lxl_numeric {
  std::unique_ptr<IntColReader> col;
  std::unique_ptr<IntColReader::Iterator> it;
  int32_t cur = -1;  // the iterator's doc: the next one not yet returned
  int32_t bound = 0;  // cur is the first doc with a value >= bound: a target below it rewinds
  bool multi = false;
  const lxl_reader* store = nullptr;
};

struct lxl_points {
  std::unique_ptr<PointsReader> pts;
};

PointsReader* lxlPointsReader(lxl_points* p) { return p->pts.get(); }

struct lxl_dict {
  const char* bytes = nullptr;
  int64_t count = 0;
  std::unique_ptr<MonoReader> ends;
};

extern "C" {

int32_t lxl_writer_stored(lxl_writer* w, int32_t n, const int32_t* docs, const int32_t* fields,
                          const uint8_t* data, const int64_t* offsets) {
  return guarded([&] {
    if (w->inverter) return fail("lxl: stored values need a plain writer");
    if (!w->stored) w->stored = std::make_unique<StoredFieldsWriter>(*w->pw);
    for (int32_t i = 0; i < n; i++) {
      int32_t f = fields[i];
      if (f < 0) return fail("lxl: bad stored field id");
      while ((size_t)f >= w->storedNames.size()) w->storedNames.push_back(std::to_string(w->storedNames.size()));
      w->stored->addValue(docs[i], w->storedNames[(size_t)f],
                          std::string_view((const char*)data + offsets[i], (size_t)(offsets[i + 1] - offsets[i])));
    }
    return 0;
  });
}

int32_t lxl_writer_numeric(lxl_writer* w, const char* name, int32_t name_len, int32_t num_docs,
                           const int32_t* docs, const int32_t* counts, const int64_t* values) {
  return guarded([&] {
    writeNumeric(w, std::string_view(name, (size_t)name_len), num_docs, docs, counts, values);
    return 0;
  });
}

int32_t lxl_writer_points(lxl_writer* w, const char* name, int32_t name_len, int64_t n,
                          const int32_t* docs, const int64_t* values) {
  return guarded([&] {
    std::vector<PointRec> pts((size_t)std::max<int64_t>(n, 0));
    for (int64_t i = 0; i < n; i++) pts[(size_t)i] = {values[i], docs[i]};
    writePoints(w, std::string_view(name, (size_t)name_len), pts);
    return 0;
  });
}

int32_t lxl_writer_dict(lxl_writer* w, const char* name, int32_t name_len, int64_t n,
                        const uint8_t* bytes, const int64_t* offsets) {
  return guarded([&] {
    writeDict(w, std::string_view(name, (size_t)name_len), n, (const char*)bytes, offsets);
    return 0;
  });
}

int32_t lxl_writer_numeric_merge(lxl_writer* w, const char* name, int32_t name_len, int32_t n,
                                 lxl_reader* const* sources, const char* const* columns,
                                 const int32_t* bases, const int32_t* const* doc_maps, int32_t multi,
                                 int64_t* stats) {
  return guarded([&] {
    std::vector<int32_t> docs, counts;
    std::vector<int64_t> values;
    for (int32_t i = 0; i < n; i++) {
      if (sources[i] == nullptr || columns[i] == nullptr) continue;
      auto info = findField(*sources[i]->postings, columns[i]);
      if (!info) continue;
      appendColumn(*sources[i]->postings, *info, doc_maps[i], bases[i], nullptr, multi != 0, docs, counts, values);
    }
    writeNumeric(w, std::string_view(name, (size_t)name_len), (int32_t)docs.size(), docs.data(),
                 multi ? counts.data() : nullptr, values.data());
    stats[0] = (int64_t)docs.size();
    stats[1] = (int64_t)values.size();
    return 0;
  });
}

int32_t lxl_writer_sorted_merge(lxl_writer* w, const char* column, int32_t column_len, const char* dict,
                                int32_t dict_len, int32_t n, lxl_reader* const* sources,
                                const char* const* columns, const char* const* dicts, const int32_t* bases,
                                const int32_t* const* doc_maps, int32_t multi, int64_t* stats) {
  return guarded([&] {
    struct Src {
      const DecodedFieldRecord* col = nullptr;
      std::optional<DictView> dict;
      std::vector<int64_t> ordMap;  // source ord -> merged ord (-1: no live doc uses it)
      std::vector<uint8_t> live;    // per source ord, whether a live doc uses it
      int64_t pos = 0;
    };
    std::vector<Src> src((size_t)n);
    for (int32_t i = 0; i < n; i++) {
      if (sources[i] == nullptr || columns[i] == nullptr || dicts[i] == nullptr) continue;
      PostingsReader& pr = *sources[i]->postings;
      Src& s = src[(size_t)i];
      s.col = findField(pr, columns[i]);
      s.dict = openDict(pr, dicts[i]);
      if (!s.col || !s.dict) {
        s.col = nullptr;
        continue;
      }
      // terms used by live docs (all of them without deletions)
      s.live.assign((size_t)s.dict->count, doc_maps[i] == nullptr ? 1 : 0);
      if (doc_maps[i] != nullptr) {
        IntColReader c(pr, *s.col);
        IntColReader::Iterator it(c);
        bool m = c.multiValued();
        for (int32_t d = it.next(); d != IntColReader::ENDDOC; d = it.next()) {
          if (doc_maps[i][d] < 0) continue;
          if (!m) {
            s.live[(size_t)it.value()] = 1;
          } else {
            auto [start, end] = c.getStartEndValueRank(it.rank());
            for (int64_t r = start; r < end; r++) s.live[(size_t)it.values().valueAt(r)] = 1;
          }
        }
      }
      s.ordMap.assign((size_t)s.dict->count, -1);
    }
    // k-way merge of the live terms (unsigned byte order)
    std::string bytes;
    std::vector<int64_t> offsets{0};
    auto skipDead = [&](Src& s) {
      while (s.pos < s.dict->count && !s.live[(size_t)s.pos]) s.pos++;
    };
    for (auto& s : src) {
      if (s.col) skipDead(s);
    }
    for (;;) {
      int32_t lowest = -1;
      std::string_view lowTerm;
      for (int32_t i = 0; i < n; i++) {
        Src& s = src[(size_t)i];
        if (!s.col || s.pos >= s.dict->count) continue;
        std::string_view t = s.dict->term(s.pos);
        if (lowest < 0 || t < lowTerm) {
          lowest = i;
          lowTerm = t;
        }
      }
      if (lowest < 0) break;
      int64_t ord = (int64_t)offsets.size() - 1;
      bytes.append(lowTerm);
      offsets.push_back((int64_t)bytes.size());
      std::string term(lowTerm);  // lowTerm may point into a source that advances below
      for (int32_t i = 0; i < n; i++) {
        Src& s = src[(size_t)i];
        if (!s.col || s.pos >= s.dict->count) continue;
        if (s.dict->term(s.pos) == term) {
          s.ordMap[(size_t)s.pos] = ord;
          s.pos++;
          skipDead(s);
        }
      }
    }
    std::vector<int32_t> docs, counts;
    std::vector<int64_t> values;
    for (int32_t i = 0; i < n; i++) {
      Src& s = src[(size_t)i];
      if (!s.col) continue;
      appendColumn(*sources[i]->postings, *s.col, doc_maps[i], bases[i], s.ordMap.data(), multi != 0, docs, counts,
                   values);
    }
    int64_t terms = (int64_t)offsets.size() - 1;
    if (!docs.empty()) {
      writeNumeric(w, std::string_view(column, (size_t)column_len), (int32_t)docs.size(), docs.data(),
                   multi ? counts.data() : nullptr, values.data());
      writeDict(w, std::string_view(dict, (size_t)dict_len), terms, bytes.data(), offsets.data());
    }
    stats[0] = (int64_t)docs.size();
    stats[1] = (int64_t)values.size();
    stats[2] = docs.empty() ? 0 : terms;
    return 0;
  });
}

int32_t lxl_writer_points_merge(lxl_writer* w, const char* name, int32_t name_len, int32_t n,
                                lxl_reader* const* sources, const char* const* fields, const int32_t* bases,
                                const int32_t* const* doc_maps, int64_t* stats) {
  return guarded([&] {
    std::vector<PointRec> pts;
    std::vector<int64_t> vals;
    std::vector<uint32_t> ids, scratch;
    int32_t maxDoc = w->pw->getMaxDoc(SpaceOrdinal::ROOT);
    std::vector<uint64_t> withPoints((size_t)(maxDoc + 63) / 64);
    for (int32_t i = 0; i < n; i++) {
      if (sources[i] == nullptr || fields[i] == nullptr) continue;
      auto info = findField(*sources[i]->postings, fields[i]);
      if (!info || info->points() == nullptr) continue;
      PointsReader in(*sources[i]->postings, *info);
      size_t m = in.maxPointsPerLeaf();
      vals.resize(m);
      ids.resize(m);
      scratch.resize(m);
      pts.reserve(pts.size() + in.pointCount());
      for (uint32_t leaf = 0; leaf < in.leafCount(); leaf++) {
        uint16_t count = in.decodeLeafInto(leaf, std::span<int64_t>(vals.data(), m), std::span<uint32_t>(ids.data(), m),
                                           std::span<uint32_t>(scratch.data(), m));
        for (uint16_t k = 0; k < count; k++) {
          int32_t nd = mapDoc(doc_maps[i], bases[i], (int32_t)ids[k]);
          if (nd < 0) continue;
          if (nd >= maxDoc) throw std::invalid_argument("lxl: merged doc beyond the segment");
          pts.push_back({vals[k], nd});
          withPoints[(size_t)nd >> 6] |= 1ULL << (nd & 63);
        }
      }
    }
    int64_t docCount = 0;
    for (uint64_t word : withPoints) docCount += std::popcount(word);
    stats[0] = (int64_t)pts.size();
    stats[1] = docCount;
    writePoints(w, std::string_view(name, (size_t)name_len), pts);
    return 0;
  });
}

int32_t lxl_writer_stored_merge(lxl_writer* w, int32_t n, lxl_reader* const* sources, const int32_t* bases,
                                const int32_t* const* doc_maps, const int32_t* const* field_maps,
                                const int32_t* field_map_lens) {
  return guarded([&] {
    if (w->inverter) return fail("lxl: stored values need a plain writer");
    if (!w->stored) w->stored = std::make_unique<StoredFieldsWriter>(*w->pw);
    StoredFieldsWriter& out = *w->stored;
    std::vector<int64_t> firstDocs, offsets;
    int32_t raw = 0;
    for (int32_t i = 0; i < n; i++) {
      if (sources[i] == nullptr) continue;  // nothing stored: the writer pads its docs
      PostingsReader& pr = *sources[i]->postings;
      const DecodedFieldRecord* info = pr.fieldInfo(Postings::STORED_DEFAULT_RESOURCE);
      if (info == nullptr) continue;
      StoredFieldsReader in(pr, *info);
      // source field (by local id) -> target name; identity when the caller's ids are unchanged
      auto names = in.fieldNames();
      std::vector<const std::string*> target(names.size(), nullptr);
      bool identity = true;
      for (size_t f = 0; f < names.size(); f++) {
        int32_t id = 0;
        auto [p, ec] = std::from_chars(names[f].data(), names[f].data() + names[f].size(), id);
        if (ec != std::errc() || id < 0) return fail("lxl: bad stored field id");
        int32_t to = id < field_map_lens[i] ? field_maps[i][id] : -1;
        if (to < 0) {
          identity = false;
          continue;
        }
        while ((size_t)to >= w->storedNames.size()) w->storedNames.push_back(std::to_string(w->storedNames.size()));
        target[f] = &w->storedNames[(size_t)to];
        if (to != id) identity = false;
      }
      // Verbatim chunk copy: no deletions maps every doc to base + doc, and compressed
      // chunks are position-independent, so they are appended without decompression.
      if (doc_maps[i] == nullptr && identity && out.canCopyChunks(in.format(), in.dictionary())
          && !StoredFieldsWriter::tooDirty(in.numChunks(), in.numDirtyChunks()) && out.adoptFieldTable(names)) {
        out.alignForRawAppend(bases[i]);
        in.readChunkDirectory(firstDocs, offsets);
        out.appendRawChunkRegion(bases[i], in.chunkRegionPtr(), in.chunkRegionBytes(), firstDocs, offsets,
                                 in.maxDoc(), in.maxChunkBytes(), in.numDirtyChunks());
        raw++;
        continue;
      }
      int32_t maxDoc = pr.maxDoc();
      for (int32_t d = 0; d < maxDoc; d++) {
        int32_t nd = doc_maps[i] == nullptr ? bases[i] + d : doc_maps[i][d];
        if (nd < 0) continue;
        in.readDoc(d, [&](std::string_view name, std::span<const std::string_view> values) {
          const std::string* t = target[(size_t)in.fieldId(name)];
          if (t == nullptr) return;
          if (values.size() == 1) out.addValue(nd, *t, values[0]);
          else out.addValues(nd, *t, values);
        });
      }
    }
    return raw;
  });
}

lxl_dict* lxl_dict_new(lxl_reader* r, const char* name, int32_t name_len, int64_t* count) {
  return guardedPtr<lxl_dict>([&]() -> lxl_dict* {
    auto info = findField(*r->postings, std::string_view(name, (size_t)name_len));
    if (!info) throw std::runtime_error("lxl: no such dictionary");
    auto d = std::make_unique<lxl_dict>();
    const auto* column = info->bytesColumn();
    if (!column || !column->endOffsets) throw std::runtime_error("lxl: dictionary has no bytes");
    d->count = info->numValues;
    d->bytes = r->postings->core().slice(column->values).data();
    d->ends = std::make_unique<MonoReader>(r->postings->core(), column->endOffsets, info->numValues, info->name);
    *count = d->count;
    return d.release();
  });
}

void lxl_dict_free(lxl_dict* d) { delete d; }

int32_t lxl_dict_lookup(lxl_dict* d, int64_t ord, uint8_t* out, int32_t cap) {
  return guarded([&] {
    if (ord < 0 || ord >= d->count) return fail("lxl: ordinal out of range");
    auto [start, end] = d->ends->valuesAt(ord);
    int64_t len = end - start;
    if (len <= cap) std::memcpy(out, d->bytes + start, (size_t)len);
    return (int32_t)len;
  });
}

lxl_stored* lxl_stored_new(lxl_reader* r) {
  return guardedPtr<lxl_stored>([&]() -> lxl_stored* {
    const DecodedFieldRecord* info = r->postings->fieldInfo(Postings::STORED_DEFAULT_RESOURCE);
    if (info == nullptr) throw std::runtime_error("lxl: no stored values in this segment");
    auto s = std::make_unique<lxl_stored>();
    s->sf = std::make_unique<StoredFieldsReader>(*r->postings, *info);
    for (auto name : s->sf->fieldNames()) {
      int32_t id = 0;
      auto [p, ec] = std::from_chars(name.data(), name.data() + name.size(), id);
      if (ec != std::errc() || p != name.data() + name.size()) throw std::runtime_error("lxl: bad stored field id");
      s->ids.push_back(id);
    }
    return s.release();
  });
}

void lxl_stored_free(lxl_stored* s) { delete s; }

int32_t lxl_stored_doc(lxl_stored* s, int32_t doc, uint8_t* out, int32_t cap) {
  return guarded([&] {
    int64_t need = 0;
    uint8_t hdr[20];
    s->sf->readDoc(doc, [&](std::string_view name, std::span<const std::string_view> values) {
      int32_t fid = s->sf->fieldId(name);
      int32_t id = s->ids[(size_t)fid];
      for (auto v : values) {
        int32_t h = putVint(hdr, (uint64_t)id);
        h += putVint(hdr + h, v.size());
        if (need + h + (int64_t)v.size() <= cap) {
          std::memcpy(out + need, hdr, (size_t)h);
          std::memcpy(out + need + h, v.data(), v.size());
        }
        need += h + (int64_t)v.size();
      }
    });
    if (need > std::numeric_limits<int32_t>::max()) return fail("lxl: stored document too large");
    return (int32_t)need;
  });
}

}  // extern "C"

namespace {

void openNumeric(lxl_numeric& c, lxl_reader* r, const char* name, int32_t name_len) {
  auto info = findField(*r->postings, std::string_view(name, (size_t)name_len));
  if (!info) throw std::runtime_error("lxl: no such numeric column");
  c.col = std::make_unique<IntColReader>(*r->postings, *info);
  c.it = std::make_unique<IntColReader::Iterator>(*c.col);
  c.multi = c.col->multiValued();
  c.store = r;
}

int32_t fillNumeric(lxl_numeric* c, int32_t target, int32_t* docs, int32_t* counts, int64_t* values, int32_t cap,
                    int32_t value_cap);
int32_t gatherNumeric(lxl_numeric* c, int32_t target, int32_t cap, int32_t* docs, int32_t* present,
                      int64_t* values);

// Positions the iterator on the first doc >= target with a value (rewinding for a target below
// what it has passed: after a gather, a fill may resume between gathered docs).
inline void seekNumeric(lxl_numeric* c, int32_t target) {
  if (target < c->bound) {
    c->it->reset();
    c->cur = -1;
  }
  if (c->cur < target) c->cur = c->it->advance(target);
  c->bound = target;
}

}  // namespace

extern "C" {

lxl_numeric* lxl_numeric_new(lxl_reader* r, const char* name, int32_t name_len) {
  return guardedPtr<lxl_numeric>([&]() -> lxl_numeric* {
    auto c = std::make_unique<lxl_numeric>();
    openNumeric(*c, r, name, name_len);
    return c.release();
  });
}

void lxl_numeric_free(lxl_numeric* c) { delete c; }

int32_t lxl_numeric_fill(lxl_numeric* c, int32_t target, int32_t* docs, int32_t* counts,
                         int64_t* values, int32_t cap, int32_t value_cap) {
  return guarded([&] { return fillNumeric(c, target, docs, counts, values, cap, value_cap); });
}

int32_t lxl_numeric_gather(lxl_numeric* c, int32_t target, int32_t cap, int32_t* docs, int32_t* present,
                           int64_t* values) {
  return guarded([&] { return gatherNumeric(c, target, cap, docs, present, values); });
}

int64_t lxl_numeric_gathers(void) { return gathers.load(std::memory_order_relaxed); }

int32_t lxl_numeric_values(lxl_numeric* c, const int32_t* docs, int32_t n, int32_t* present, int64_t* values) {
  return guarded([&]() -> int32_t {
    if (c->multi) return fail("lxl: values need a single-valued column");
    auto& it = *c->it;
    for (int32_t i = 0; i < n; i++) {
      seekNumeric(c, docs[i]);
      bool has = c->cur == docs[i];
      present[i] = has;
      values[i] = has ? it.value() : 0;
    }
    return n;
  });
}

int32_t lxl_numeric_fill_once(lxl_reader* r, const char* name, int32_t name_len, int32_t target, int32_t* docs,
                              int32_t* counts, int64_t* values, int32_t cap, int32_t value_cap) {
  return guarded([&] {
    lxl_numeric c;
    openNumeric(c, r, name, name_len);
    return fillNumeric(&c, target, docs, counts, values, cap, value_cap);
  });
}

int32_t lxl_numeric_layout(lxl_reader* r, const char* name, int32_t name_len, int64_t* out) {
  return guarded([&]() -> int32_t {
    auto info = findField(*r->postings, std::string_view(name, (size_t)name_len));
    if (!info) throw std::runtime_error("lxl: no such numeric column");
    IntColReader col(*r->postings, *info);
    if (col.multiValued()) return 0;
    const auto* number = info->numberColumn();
    if (!number) throw std::runtime_error("lxl: numeric field has no column");
    auto blocks = r->postings->core().slice(number->blocks());
    auto index = r->postings->core().slice(number->index());
    out[0] = (int64_t)(uintptr_t)blocks.data();
    out[1] = (int64_t)(index.data() - blocks.data());
    out[2] = col.numValues();
    out[3] = col.docsReader().allRows() ? 1 : 0;
    return 1;
  });
}

int32_t lxl_numeric_docs(lxl_reader* r, const char* name, int32_t name_len, uint64_t* bits, int32_t words) {
  return guarded([&]() -> int32_t {
    auto info = findField(*r->postings, std::string_view(name, (size_t)name_len));
    if (!info) throw std::runtime_error("lxl: no such numeric column");
    IntColReader col(*r->postings, *info);
    IntColReader::SparseIterator it(col);
    int32_t n = 0;
    for (int32_t d = it.next(); d != IntColReader::ENDDOC; d = it.next()) {
      if ((d >> 6) >= words) return fail("lxl: doc past the bitset");
      bits[d >> 6] |= 1ULL << (d & 63);
      n++;
    }
    return n;
  });
}

}  // extern "C"

namespace {

// Up to cap docs >= target with their values, as lxl_numeric_fill.
int32_t fillNumeric(lxl_numeric* c, int32_t target, int32_t* docs, int32_t* counts, int64_t* values, int32_t cap,
                    int32_t value_cap) {
  auto& it = *c->it;
  seekNumeric(c, target);
  int32_t n = 0;
  int32_t nv = 0;
  while (c->cur != IntColReader::ENDDOC && n < cap) {
    if (c->multi) {
      auto [start, end] = c->col->getStartEndValueRank(it.rank());
      int32_t k = (int32_t)(end - start);
      if (nv + k > value_cap) {
        if (n == 0) return fail("lxl: value buffer too small");
        break;
      }
      for (int32_t j = 0; j < k; j++) values[nv++] = it.values().valueAt(start + j);
      counts[n] = k;
    } else {
      values[n] = it.value();
    }
    docs[n++] = c->cur;
    c->bound = c->cur + 1;
    c->cur = it.next();
  }
  return n;
}

// The calling thread's hinted matches (see HitWindow) from target on, at most cap: docs, whether
// each has a value and the values (single-valued columns); 0 if target is not one of them.
int32_t gatherNumeric(lxl_numeric* c, int32_t target, int32_t cap, int32_t* docs, int32_t* present,
                      int64_t* values) {
  if (c->multi) return fail("lxl: gathering needs a single-valued column");
  const HitWindow& w = hitWindow;
  if (w.store != c->store) return 0;
  auto at = std::lower_bound(w.docs.begin(), w.docs.end(), target);
  if (at == w.docs.end() || *at != target) return 0;
  auto& it = *c->it;
  int32_t m = 0;
  for (; at != w.docs.end() && m < cap; ++at, ++m) {
    int32_t t = *at;
    seekNumeric(c, t);
    docs[m] = t;
    present[m] = c->cur == t;
    values[m] = c->cur == t ? it.value() : 0;
  }
  gathers.fetch_add(1, std::memory_order_relaxed);
  return m;
}

}  // namespace

// The best sort key any value of a column block can have (its zone's max, or min when ascending),
// or nullopt when the zone cannot bound keys (float/double bits with negative values, whose raw
// order is not numeric order).
static inline std::optional<int64_t> blockBest(const NumBlockZone& z, int32_t kind, bool reverse) {
  if (kind != LXL_SORT_LONG && z.min < 0) return std::nullopt;
  return sortKey(kind, reverse ? z.max : z.min);
}

// The best k docs of a segment by a single-valued column's sort key, offered matching docs in
// increasing order. Ties go to the lower doc, whatever the direction (Lucene's). Without a column
// (no values in the segment), every doc takes the missing key.
template <typename It>
class ColumnTopK {
  IntColReader* col;
  std::optional<It> it;
  int32_t kind;
  int32_t k;
  bool reverse;
  bool dense;
  int64_t missing;
  // As the heap's "less", the heap's top is the worst kept, and sort_heap yields best first.
  std::vector<std::pair<int64_t, int32_t>> heap;
  int32_t cur = -1;
  // zone pruning: once k docs are kept, a leaf/block whose best key cannot beat the worst kept is skipped
  int64_t zoneIdx = -1;
  std::optional<int64_t> zoneBest;

  // before(a, b): a ranks before b
  bool before(const std::pair<int64_t, int32_t>& a, const std::pair<int64_t, int32_t>& b) const {
    if (a.first != b.first) return reverse ? a.first > b.first : a.first < b.first;
    return a.second < b.second;
  }

  // strictly better key (docs come in increasing order, so a tie with the worst kept never enters)
  bool betterKey(int64_t a, int64_t b) const { return reverse ? a > b : a < b; }

public:
  ColumnTopK(IntColReader* col, int32_t kind, int32_t k, bool reverse, int64_t missing)
      : col(col),
        kind(kind),
        k(k),
        reverse(reverse),
        dense(col != nullptr && col->leafBounded() && col->leafMeta().numLeafZones() > 0),
        missing(missing) {
    if (col != nullptr) it.emplace(*col);
    heap.reserve((size_t)k);
  }

  void offer(int32_t d) {
    bool full = (int32_t)heap.size() == k;
    int64_t key = missing;
    if (dense) {
      if (full) {
        int64_t leaf = (int64_t)d / (int64_t)NumColumnFormat::LEAF_ZONE_SIZE;
        if (leaf != zoneIdx) {
          zoneIdx = leaf;
          zoneBest = blockBest(col->leafMeta().leafZone(leaf), kind, reverse);
        }
        if (zoneBest && !betterKey(*zoneBest, heap.front().first)) return;
      }
      key = sortKey(kind, it->values().valueAt(d));
    } else if (it) {
      if (cur < d) cur = it->advance(d);
      if (cur == d) {
        if (full) {
          int64_t block = it->rank() / (int64_t)IntColReader::BLOCK_SIZE;
          if (block != zoneIdx) {
            zoneIdx = block;
            zoneBest = blockBest(col->blockZone(block), kind, reverse);
          }
          if (zoneBest && !betterKey(*zoneBest, heap.front().first)) return;
        }
        key = sortKey(kind, it->value());
      }
    } else if (full) {
      return;  // every key is the missing one: the lowest docs are kept
    }
    std::pair<int64_t, int32_t> e{key, d};
    auto less = [this](const auto& a, const auto& b) { return before(a, b); };
    if (!full) {
      heap.push_back(e);
      std::push_heap(heap.begin(), heap.end(), less);
    } else if (before(e, heap.front())) {
      std::pop_heap(heap.begin(), heap.end(), less);
      heap.back() = e;
      std::push_heap(heap.begin(), heap.end(), less);
    }
  }

  void offerWindow(const int32_t* docs, int32_t n) {
    if (!dense) {
      for (int32_t j = 0; j < n; j++) offer(docs[j]);
      return;
    }
    int32_t j = 0;
    while (j < n) {
      if ((int32_t)heap.size() == k) {
        int64_t leaf = (int64_t)docs[j] / (int64_t)NumColumnFormat::LEAF_ZONE_SIZE;
        if (leaf != zoneIdx) {
          zoneIdx = leaf;
          zoneBest = blockBest(col->leafMeta().leafZone(leaf), kind, reverse);
        }
        if (zoneBest && !betterKey(*zoneBest, heap.front().first)) {
          int32_t nextLeafDoc = (int32_t)((leaf + 1) * (int64_t)NumColumnFormat::LEAF_ZONE_SIZE);
          j++;
          while (j < n && docs[j] < nextLeafDoc) j++;
          continue;
        }
      }
      offer(docs[j]);
      j++;
    }
  }

  // Writes the kept docs best first; returns how many.
  int32_t finish(int32_t* docs_out, int64_t* keys_out) {
    std::sort_heap(heap.begin(), heap.end(), [this](const auto& a, const auto& b) { return before(a, b); });
    for (size_t i = 0; i < heap.size(); i++) {
      keys_out[i] = heap[i].first;
      docs_out[i] = heap[i].second;
    }
    return (int32_t)heap.size();
  }
};

static inline bool canUseLeafOrder(const IntColReader& col, int32_t kind) {
  const auto& meta = col.leafMeta();
  if (col.numValues() <= 0 || meta.numLeafZones() <= 0) return false;
  if (kind == LXL_SORT_LONG) return true;
  // Float/double raw IEEE bits match numeric sortKey order iff all values are non-negative.
  return meta.leafZone(meta.leafByMinAscending(0)).min >= 0;
}

static int32_t firstKDocs(const uint64_t* matches, int32_t max_doc, int32_t k, int64_t key, int32_t* docs_out,
                          int64_t* keys_out) {
  int32_t out = 0;
  if (matches == nullptr) {
    int32_t n = std::min(k, max_doc);
    for (int32_t d = 0; d < n; d++) {
      docs_out[d] = d;
      keys_out[d] = key;
    }
    return n;
  }
  size_t words = FixedBitSet::sizeInWords(max_doc);
  for (size_t w = 0; w < words && out < k; w++) {
    uint64_t word = matches[w];
    while (word != 0 && out < k) {
      int32_t d = (int32_t)(w << 6) + std::countr_zero(word);
      word &= word - 1;
      if (d >= max_doc) return out;
      docs_out[out] = d;
      keys_out[out] = key;
      out++;
    }
  }
  return out;
}

// Bound-order leaf top-k over a single-valued numeric column for a segment where `matches`
// (nullptr = all [0, max_doc)) marks the eligible docs. Visits persisted LeafMeta visit orders
// (leafByMinAscending / leafByMaxDescending) best-bound-first so full-segment sorts touch only the
// winning 512-value leaves instead of scanning every doc.
static int32_t columnTopKBoundOrder(IntColReader& col, int32_t kind, const uint64_t* matches, int32_t max_doc,
                                    int32_t k, bool reverse, int64_t missing, int32_t* docs_out, int64_t* keys_out) {
  assert(!col.multiValued());
  assert(canUseLeafOrder(col, kind));
  const auto& meta = col.leafMeta();
  const int64_t numLeaves = meta.numLeafZones();
  const int64_t numValues = col.numValues();
  const bool dense = col.docsReader().allRows();
  const screaming::BitSet* docsBits = dense ? nullptr : col.docsReader().bitset();

  auto before = [reverse](const std::pair<int64_t, int32_t>& a, const std::pair<int64_t, int32_t>& b) {
    if (a.first != b.first) return reverse ? a.first > b.first : a.first < b.first;
    return a.second < b.second;
  };
  auto betterKey = [reverse](int64_t a, int64_t b) { return reverse ? a > b : a < b; };

  std::vector<std::pair<int64_t, int32_t>> heap;
  heap.reserve((size_t)k);

  auto offer = [&](int64_t key, int32_t doc) {
    std::pair<int64_t, int32_t> e{key, doc};
    if ((int32_t)heap.size() < k) {
      heap.push_back(e);
      std::push_heap(heap.begin(), heap.end(), before);
    } else if (before(e, heap.front())) {
      std::pop_heap(heap.begin(), heap.end(), before);
      heap.back() = e;
      std::push_heap(heap.begin(), heap.end(), before);
    }
  };

  auto hasMatchInRange = [matches](int32_t docStart, int32_t docEnd) -> bool {
    if (matches == nullptr) return true;
    int32_t w0 = docStart >> 6;
    int32_t wEnd = (docEnd - 1) >> 6;
    for (int32_t w = w0; w <= wEnd; w++) {
      uint64_t word = matches[w];
      if (w == w0 && (docStart & 63) != 0) word &= (~0ULL << (docStart & 63));
      if (w == wEnd && (docEnd & 63) != 0) word &= ((1ULL << (docEnd & 63)) - 1);
      if (word != 0) return true;
    }
    return false;
  };

  int64_t decoded[NumColumn::BULK_SIZE];
  constexpr int64_t LEAF_SZ = NumColumnFormat::LEAF_ZONE_SIZE;

  for (int64_t rank = 0; rank < numLeaves; rank++) {
    uint32_t leaf = reverse ? meta.leafByMaxDescending(rank) : meta.leafByMinAscending(rank);
    NumBlockZone z = meta.leafZone(leaf);
    int64_t leafBest = sortKey(kind, reverse ? z.max : z.min);
    int64_t rankStart = (int64_t)leaf * LEAF_SZ;
    int64_t rankEnd = std::min(rankStart + LEAF_SZ, numValues);

    if ((int32_t)heap.size() == k) {
      int64_t worstKey = heap.front().first;
      if (betterKey(worstKey, leafBest)) break;  // monotonic visit order: no remaining leaf can compete
      if (leafBest == worstKey) {
        // Ties in leafVisitOrder are ordered by ascending leaf (hence ascending doc IDs).
        if (dense) {
          if ((int32_t)rankStart >= heap.front().second) break;
        } else {
          if (rankStart >= (int64_t)heap.front().second) break;
          if (docsBits != nullptr && docsBits->select((int32_t)rankStart) >= heap.front().second) break;
        }
      }
    }

    if (dense) {
      int32_t docStart = (int32_t)rankStart;
      int32_t docEnd = (int32_t)std::min<int64_t>(rankEnd, max_doc);
      if (docStart >= docEnd) continue;
      if (!hasMatchInRange(docStart, docEnd)) continue;

      for (int32_t fStart = docStart; fStart < docEnd;) {
        uint32_t count = 0;
        int64_t base = col.decodeValueSubBlock(fStart, decoded, count);
        int32_t off = (int32_t)(fStart - base);
        int32_t n = std::min<int32_t>(docEnd - fStart, (int32_t)count - off);
        if (n <= 0) break;
        if (matches == nullptr) {
          for (int32_t j = 0; j < n; j++) {
            int64_t key = sortKey(kind, decoded[off + j]);
            if ((int32_t)heap.size() < k || betterKey(key, heap.front().first) ||
                (key == heap.front().first && (fStart + j) < heap.front().second)) {
              offer(key, fStart + j);
            }
          }
        } else {
          int32_t lim = fStart + n;
          int32_t w0 = fStart >> 6;
          int32_t wEnd = (lim - 1) >> 6;
          for (int32_t w = w0; w <= wEnd; w++) {
            uint64_t word = matches[w];
            if (w == w0 && (fStart & 63) != 0) word &= (~0ULL << (fStart & 63));
            if (w == wEnd && (lim & 63) != 0) word &= ((1ULL << (lim & 63)) - 1);
            while (word != 0) {
              int32_t d = (w << 6) + std::countr_zero(word);
              word &= word - 1;
              int64_t key = sortKey(kind, decoded[off + (d - fStart)]);
              if ((int32_t)heap.size() < k || betterKey(key, heap.front().first) ||
                  (key == heap.front().first && d < heap.front().second)) {
                offer(key, d);
              }
            }
          }
        }
        fStart += n;
      }
    } else if (docsBits != nullptr) {
      int32_t firstDoc = docsBits->select((int32_t)rankStart);
      if (firstDoc >= max_doc) continue;
      auto docIt = col.docsReader().bitmapIterator();
      int32_t d = docIt.advance(firstDoc);
      for (int64_t fStart = rankStart; fStart < rankEnd && d < max_doc;) {
        uint32_t count = 0;
        int64_t base = col.decodeValueSubBlock(fStart, decoded, count);
        int32_t off = (int32_t)(fStart - base);
        int32_t n = (int32_t)std::min<int64_t>(rankEnd - fStart, (int64_t)count - off);
        if (n <= 0) break;
        for (int32_t j = 0; j < n && d < max_doc; j++) {
          if (matches == nullptr || ((matches[d >> 6] >> (d & 63)) & 1ULL) != 0) {
            int64_t key = sortKey(kind, decoded[off + j]);
            if ((int32_t)heap.size() < k || betterKey(key, heap.front().first) ||
                (key == heap.front().first && d < heap.front().second)) {
              offer(key, d);
            }
          }
          d = docIt.next();
        }
        fStart += n;
      }
    }
  }

  // Handle missing docs (only possible when !dense) if missing_key can enter top k.
  if (!dense && ((int32_t)heap.size() < k || !betterKey(heap.front().first, missing))) {
    auto docIt = col.docsReader().bitmapIterator();
    int32_t nextPresent = docsBits != nullptr ? docIt.next() : max_doc;
    int32_t missingOffered = 0;
    int32_t d = 0;
    while (d < max_doc && missingOffered < k) {
      if ((int32_t)heap.size() == k) {
        if (betterKey(heap.front().first, missing)) break;
        if (heap.front().first == missing && d >= heap.front().second) break;
      }
      if (matches != nullptr) {
        int32_t w = d >> 6;
        uint64_t word = matches[w] & (~0ULL << (d & 63));
        while (word == 0) {
          w++;
          if ((w << 6) >= max_doc) {
            d = max_doc;
            break;
          }
          word = matches[w];
        }
        if (d >= max_doc) break;
        d = (w << 6) + std::countr_zero(word);
        if (d >= max_doc) break;
      }
      if (nextPresent < d) nextPresent = docIt.advance(d);
      if (nextPresent == d) {
        nextPresent = docIt.next();
        d++;
        continue;
      }
      offer(missing, d);
      missingOffered++;
      d++;
    }
  }

  std::sort_heap(heap.begin(), heap.end(), before);
  for (size_t i = 0; i < heap.size(); i++) {
    keys_out[i] = heap[i].first;
    docs_out[i] = heap[i].second;
  }
  return (int32_t)heap.size();
}

template <typename It>
static int32_t columnTopK(IntColReader& col, int32_t kind, const uint64_t* matches, int32_t max_doc, int32_t k,
                          bool reverse, int64_t missing, int32_t* docs_out, int64_t* keys_out) {
  ColumnTopK<It> top(&col, kind, k, reverse, missing);
  size_t words = FixedBitSet::sizeInWords(max_doc);
  for (size_t w = 0; w < words; w++) {
    uint64_t word = matches[w];
    while (word != 0) {
      int32_t d = (int32_t)(w << 6) + std::countr_zero(word);
      word &= word - 1;
      if (d >= max_doc) break;
      top.offer(d);
    }
  }
  return top.finish(docs_out, keys_out);
}

// The best k docs of a segment by up to LXL_MAX_SORT_KEYS single-valued columns' sort keys in
// turn, then doc (Lucene's multi-field sort), offered matching docs in increasing order. A later
// column is read only when the earlier keys tie the worst kept doc; the first column's zones skip
// blocks as ColumnTopK's do. A key without a column (no values in the segment) is its missing key.
template <typename It>
class ColumnsTopK {
  struct Key {
    IntColReader* col;
    std::optional<It> it;
    int32_t cur = -1;
    int32_t kind;
    bool reverse;
    int64_t missing;
  };
  struct Entry {
    std::array<int64_t, LXL_MAX_SORT_KEYS> keys;
    int32_t doc;
  };
  std::vector<Key> cols;
  int32_t k;
  std::vector<Entry> heap;  // as ColumnTopK's: the top is the worst kept
  int64_t zoneBlock = -1;
  std::optional<int64_t> zoneBest;

  // <0: a ranks before b by key i, >0: after, 0: tie
  int compare(size_t i, int64_t a, int64_t b) const {
    if (a == b) return 0;
    return (a < b) != cols[i].reverse ? -1 : 1;
  }

  bool before(const Entry& a, const Entry& b) const {
    for (size_t i = 0; i < cols.size(); i++) {
      int c = compare(i, a.keys[i], b.keys[i]);
      if (c != 0) return c < 0;
    }
    return a.doc < b.doc;
  }

  int64_t key(size_t i, int32_t d) {
    Key& c = cols[i];
    if (!c.it) return c.missing;
    if (c.cur < d) c.cur = c.it->advance(d);
    return c.cur == d ? sortKey(c.kind, c.it->value()) : c.missing;
  }

public:
  ColumnsTopK(std::span<IntColReader* const> columns, const int32_t* kinds, const int32_t* reverses,
              const int64_t* missings, int32_t k)
      : k(k) {
    cols.reserve(columns.size());
    for (size_t i = 0; i < columns.size(); i++) {
      cols.push_back(Key{columns[i], std::nullopt, -1, kinds[i], reverses[i] != 0, missings[i]});
      if (columns[i] != nullptr) cols.back().it.emplace(*columns[i]);
    }
    heap.reserve((size_t)k);
  }

  void offer(int32_t d) {
    bool full = (int32_t)heap.size() == k;
    Entry e;
    e.doc = d;
    size_t i = 0;
    if (full) {
      const Entry& worst = heap.front();
      Key& c0 = cols[0];
      if (c0.it) {
        if (c0.cur < d) c0.cur = c0.it->advance(d);
        if (c0.cur == d) {
          int64_t block = c0.it->rank() / (int64_t)IntColReader::BLOCK_SIZE;
          if (block != zoneBlock) {
            zoneBlock = block;
            zoneBest = blockBest(c0.col->blockZone(block), c0.kind, c0.reverse);
          }
          if (zoneBest && compare(0, *zoneBest, worst.keys[0]) > 0) return;
        }
      }
      // keys until one differs from the worst kept: after it, the doc ranks after (a later doc
      // with equal keys ranks after too)
      for (; i < cols.size(); i++) {
        e.keys[i] = key(i, d);
        int c = compare(i, e.keys[i], worst.keys[i]);
        if (c > 0) return;
        if (c < 0) break;
      }
      if (i == cols.size()) return;
      i++;
    }
    for (; i < cols.size(); i++) e.keys[i] = key(i, d);
    auto less = [this](const Entry& a, const Entry& b) { return before(a, b); };
    if (!full) {
      heap.push_back(e);
      std::push_heap(heap.begin(), heap.end(), less);
    } else {
      std::pop_heap(heap.begin(), heap.end(), less);
      heap.back() = e;
      std::push_heap(heap.begin(), heap.end(), less);
    }
  }

  // Writes the kept docs best first, each doc's keys at keys_out[j * columns]; returns how many.
  int32_t finish(int32_t* docs_out, int64_t* keys_out) {
    std::sort_heap(heap.begin(), heap.end(), [this](const Entry& a, const Entry& b) { return before(a, b); });
    for (size_t j = 0; j < heap.size(); j++) {
      docs_out[j] = heap[j].doc;
      for (size_t i = 0; i < cols.size(); i++) keys_out[j * cols.size() + i] = heap[j].keys[i];
    }
    return (int32_t)heap.size();
  }
};

template <typename It>
static int32_t columnsTopK(std::span<IntColReader* const> cols, const int32_t* kinds, const int32_t* reverses,
                           const int64_t* missings, const uint64_t* matches, int32_t max_doc, int32_t k,
                           int32_t* docs_out, int64_t* keys_out) {
  ColumnsTopK<It> top(cols, kinds, reverses, missings, k);
  size_t words = FixedBitSet::sizeInWords(max_doc);
  for (size_t w = 0; w < words; w++) {
    uint64_t word = matches[w];
    while (word != 0) {
      int32_t d = (int32_t)(w << 6) + std::countr_zero(word);
      word &= word - 1;
      if (d >= max_doc) break;
      top.offer(d);
    }
  }
  return top.finish(docs_out, keys_out);
}

extern "C" {

int32_t lxl_column_top_k(lxl_reader* r, const char* name, int32_t name_len, int32_t kind, const uint64_t* matches,
                         int32_t num_matches, int32_t max_doc, int32_t k, int32_t reverse, int64_t missing_key,
                         int32_t* docs_out, int64_t* keys_out) {
  return guarded([&]() -> int32_t {
    if (k <= 0 || num_matches == 0) return 0;
    auto info = findField(*r->postings, std::string_view(name, (size_t)name_len));
    if (!info) throw std::runtime_error("lxl: no such column");
    IntColReader col(*r->postings, *info);
    if (col.multiValued()) throw std::invalid_argument("lxl: sorting needs a single-valued column");
    // a few matches skip far between values: decode them one by one
    if ((int64_t)num_matches * 16 < max_doc) {
      return columnTopK<IntColReader::SparseIterator>(col, kind, matches, max_doc, k, reverse != 0, missing_key,
                                                     docs_out, keys_out);
    }
    if (canUseLeafOrder(col, kind)) {
      return columnTopKBoundOrder(col, kind, matches, max_doc, k, reverse != 0, missing_key, docs_out, keys_out);
    }
    return columnTopK<IntColReader::BulkIterator>(col, kind, matches, max_doc, k, reverse != 0, missing_key, docs_out,
                                                 keys_out);
  });
}

int32_t lxl_columns_top_k(int32_t n, lxl_reader* const* stores, const char* const* names, const int32_t* name_lens,
                          const int32_t* kinds, const int32_t* reverses, const int64_t* missing_keys,
                          const uint64_t* matches, int32_t num_matches, int32_t max_doc, int32_t k, int32_t* docs_out,
                          int64_t* keys_out) {
  return guarded([&]() -> int32_t {
    if (n < 1 || n > LXL_MAX_SORT_KEYS) throw std::invalid_argument("lxl: bad number of sort columns");
    if (k <= 0 || num_matches == 0) return 0;
    std::vector<std::optional<IntColReader>> readers((size_t)n);
    std::vector<IntColReader*> cols((size_t)n, nullptr);
    for (int32_t i = 0; i < n; i++) {
      if (names[i] == nullptr) continue;  // no values in this segment
      auto info = findField(*stores[i]->postings, std::string_view(names[i], (size_t)name_lens[i]));
      if (!info) throw std::runtime_error("lxl: no such column");
      readers[(size_t)i].emplace(*stores[i]->postings, *info);
      if (readers[(size_t)i]->multiValued()) throw std::invalid_argument("lxl: sorting needs single-valued columns");
      cols[(size_t)i] = &*readers[(size_t)i];
    }
    std::span<IntColReader* const> span(cols);
    // as lxl_column_top_k: a few matches skip far between values
    if ((int64_t)num_matches * 16 < max_doc) {
      return columnsTopK<IntColReader::SparseIterator>(span, kinds, reverses, missing_keys, matches, max_doc, k,
                                                      docs_out, keys_out);
    }
    return columnsTopK<IntColReader::BulkIterator>(span, kinds, reverses, missing_keys, matches, max_doc, k, docs_out,
                                                  keys_out);
  });
}

int32_t lxl_multi_top_k_sorted(lxl_multi* m, const uint8_t* query, int64_t query_len, const uint64_t* const* live,
                               const int32_t* num_live, int32_t num_slots, const uint64_t* const* slot_bits,
                               const int32_t* slot_counts, int32_t num_cols, lxl_reader* const* col_stores,
                               const char* const* col_names, lxl_points* const* col_points,
                               const int64_t* col_offsets, lxl_reader* const* sort_stores,
                               const char* const* sort_cols, int32_t kind, int32_t k, int32_t reverse,
                               int64_t missing_key, int32_t* seg_counts, int32_t* docs_out, int64_t* keys_out,
                               int64_t* total_hits) {
  return guarded([&]() -> int32_t {
    if (k <= 0) throw std::invalid_argument("lxl: k must be positive");
    MultiCall call(m, query, query_len, live, num_live, num_slots, slot_bits, slot_counts, num_cols, col_stores,
                   col_names, col_points, col_offsets);
    Prepared& prepared = *call.prepared;
    int64_t count = 0;
    auto* w = prepared.weight(0);
    for (size_t i = 0; i < call.n; i++) {
      seg_counts[i] = 0;
      if (live[i] != nullptr && num_live[i] == 0) continue;
      Segment& seg = call.segments[i];
      int32_t maxDoc = seg.maxDoc();
      if (maxDoc == 0) continue;
      int64_t constant = constantCountOf(*w, seg, prepared.pool);
      if (constant == 0) continue;
      std::optional<IntColReader> col;
      if (sort_stores[i] != nullptr) {
        auto info = findField(*sort_stores[i]->postings, std::string_view(sort_cols[i]));
        if (!info) throw std::runtime_error("lxl: no such column");
        col.emplace(*sort_stores[i]->postings, *info);
        if (col->multiValued()) throw std::invalid_argument("lxl: sorting needs a single-valued column");
      }
      int32_t* segDocs = docs_out + i * (size_t)k;
      int64_t* segKeys = keys_out + i * (size_t)k;
      if (constant == maxDoc) {
        // Every doc in [0, maxDoc) matches the query; live[i] (if any) is the exact match set.
        count += live[i] != nullptr ? (int64_t)num_live[i] : (int64_t)maxDoc;
        if (!col || col->numValues() == 0) {
          seg_counts[i] = firstKDocs(live[i], maxDoc, k, missing_key, segDocs, segKeys);
          continue;
        }
        if (live[i] != nullptr && (int64_t)num_live[i] * 32 < maxDoc) {
          seg_counts[i] = columnTopK<IntColReader::SparseIterator>(*col, kind, live[i], maxDoc, k, reverse != 0,
                                                                   missing_key, segDocs, segKeys);
          continue;
        }
        if (canUseLeafOrder(*col, kind)) {
          seg_counts[i] = columnTopKBoundOrder(*col, kind, live[i], maxDoc, k, reverse != 0, missing_key, segDocs,
                                               segKeys);
          continue;
        }
        // Fallback for negative float/double bits when all docs match.
        if (live[i] != nullptr) {
          seg_counts[i] = columnTopK<IntColReader::BulkIterator>(*col, kind, live[i], maxDoc, k, reverse != 0,
                                                                 missing_key, segDocs, segKeys);
        } else {
          ColumnTopK<IntColReader::BulkIterator> top(&*col, kind, k, reverse != 0, missing_key);
          for (int32_t d = 0; d < maxDoc; d++) top.offer(d);
          seg_counts[i] = top.finish(segDocs, segKeys);
        }
        continue;
      }
      auto* supplier = w->scorerSupplier(prepared.pool, seg);
      if (supplier == nullptr) continue;
      DocSet* filter = call.filterOf(i);
      // each segment's matches go straight to its top k, as they are found: no match bits
      auto collect = [&](auto& top) {
        if (BulkScorer* bulk = bulkFor(prepared.pool, *supplier, Query::ExecutionUse::MATCH_WINDOWS)) {
          int32_t cursor = 0;
          while (cursor != PostingsReader::END && cursor < maxDoc) {
            ScoreWindow window;
            int32_t next = bulk->matchNextWindow(window, filter, cursor, maxDoc);
            top.offerWindow(window.docs.data(), window.size);
            count += window.size;
            if (next == PostingsReader::END) break;
            cursor = next;
          }
        } else if (auto* s = pullScorer(prepared.pool, *supplier)) {
          for (int32_t d = s->next(); d != PostingsReader::END; d = s->next()) {
            if (filter != nullptr && !filter->get(d)) continue;
            top.offer(d);
            count++;
          }
        }
        return top.finish(segDocs, segKeys);
      };
      IntColReader* c = col ? &*col : nullptr;
      // a few matches skip far between values: decode them one by one
      if (std::min<int64_t>(supplier->cost(), maxDoc) * 16 < maxDoc) {
        ColumnTopK<IntColReader::SparseIterator> top(c, kind, k, reverse != 0, missing_key);
        seg_counts[i] = collect(top);
      } else {
        ColumnTopK<IntColReader::BulkIterator> top(c, kind, k, reverse != 0, missing_key);
        seg_counts[i] = collect(top);
      }
    }
    *total_hits = count;
    return 0;
  });
}

}  // extern "C"

namespace {

// Visits each matching doc (ascending) with the column's values for it (empty: no value).
template <typename It, typename F>
void forEachMatch(IntColReader& col, const uint64_t* matches, int32_t max_doc, F&& f) {
  It it(col);
  bool multi = col.multiValued();
  int32_t cur = -1;
  thread_local std::vector<int64_t> tlVals;
  auto& vals = tlVals;  // one TLS lookup per call, not per doc
  size_t words = FixedBitSet::sizeInWords(max_doc);
  if (!multi && col.docsWithField() >= max_doc) {
    // every doc has a value, so a doc's value rank is the doc itself: read values straight from
    // the decoded frames, without stepping the docs iterator
    auto& values = it.values();
    for (size_t w = 0; w < words; w++) {
      uint64_t word = matches[w];
      while (word != 0) {
        int32_t d = (int32_t)(w << 6) + std::countr_zero(word);
        word &= word - 1;
        if (d >= max_doc) return;
        int64_t one = values.valueAt(d);
        f(d, std::span<const int64_t>(&one, 1));
      }
    }
    return;
  }
  for (size_t w = 0; w < words; w++) {
    uint64_t word = matches[w];
    while (word != 0) {
      int32_t d = (int32_t)(w << 6) + std::countr_zero(word);
      word &= word - 1;
      if (d >= max_doc) return;
      if (cur < d) cur = it.advance(d);
      if (cur != d) {
        f(d, std::span<const int64_t>());
      } else if (!multi) {
        int64_t one = it.value();
        f(d, std::span<const int64_t>(&one, 1));
      } else {
        vals.clear();
        auto [start, end] = col.getStartEndValueRank(it.rank());
        for (auto i = start; i < end; i++) vals.push_back(it.values().valueAt(i));
        f(d, std::span<const int64_t>(vals));
      }
    }
  }
}

// As forEachMatch, for the n matching docs listed (ascending) in docs. Kept apart from the bitset
// walk: sharing one loop body made the compiler's code for that walk measurably slower.
template <typename It, typename F>
void forEachListed(IntColReader& col, const int32_t* docs, int32_t n, int32_t max_doc, F&& f) {
  It it(col);
  bool multi = col.multiValued();
  int32_t cur = -1;
  thread_local std::vector<int64_t> tlVals;
  auto& vals = tlVals;  // one TLS lookup per call, not per doc
  if (!multi && col.docsWithField() >= max_doc) {
    auto& values = it.values();
    for (int32_t i = 0; i < n; i++) {
      int32_t d = docs[i];
      int64_t one = values.valueAt(d);
      f(d, std::span<const int64_t>(&one, 1));
    }
    return;
  }
  for (int32_t i = 0; i < n; i++) {
    int32_t d = docs[i];
    if (cur < d) cur = it.advance(d);
    if (cur != d) {
      f(d, std::span<const int64_t>());
    } else if (!multi) {
      int64_t one = it.value();
      f(d, std::span<const int64_t>(&one, 1));
    } else {
      vals.clear();
      auto [start, end] = col.getStartEndValueRank(it.rank());
      for (auto v = start; v < end; v++) vals.push_back(it.values().valueAt(v));
      f(d, std::span<const int64_t>(vals));
    }
  }
}

// As forEachMatch over the column `name`; docs, when not null, lists the matches instead of matches.
template <typename F>
void scanColumn(lxl_reader* r, const char* name, int32_t name_len, const uint64_t* matches, const int32_t* docs,
                int32_t num_matches, int32_t max_doc, F&& f) {
  auto info = findField(*r->postings, std::string_view(name, (size_t)name_len));
  if (!info) throw std::runtime_error("lxl: no such column");
  IntColReader col(*r->postings, *info);
  bool sparse = (int64_t)num_matches * 16 < max_doc;
  if (docs != nullptr) {
    if (sparse) {
      forEachListed<IntColReader::SparseIterator>(col, docs, num_matches, max_doc, f);
    } else {
      forEachListed<IntColReader::BulkIterator>(col, docs, num_matches, max_doc, f);
    }
  } else if (sparse) {
    forEachMatch<IntColReader::SparseIterator>(col, matches, max_doc, f);
  } else {
    forEachMatch<IntColReader::BulkIterator>(col, matches, max_doc, f);
  }
}

template <typename F>
void scanColumn(lxl_reader* r, const char* name, int32_t name_len, const uint64_t* matches, int32_t num_matches,
                int32_t max_doc, F&& f) {
  scanColumn(r, name, name_len, matches, nullptr, num_matches, max_doc, std::forward<F>(f));
}

}  // namespace

namespace {

// Sets in out every doc with a point in [lo, hi].
void pointsFill(PointsReader& pts, int64_t lo, int64_t hi, int32_t max_doc, uint64_t* out) {
  if (lo > hi) return;
  uint32_t n = pts.leafCount();
  thread_local std::vector<int64_t> tlVals;
  thread_local std::vector<uint32_t> tlIds, tlScratch;
  auto& vals = tlVals;  // one TLS lookup per call, not per point
  auto& ids = tlIds;
  auto& scratch = tlScratch;
  size_t m = pts.maxPointsPerLeaf();
  if (vals.size() < m) {
    vals.resize(m);
    ids.resize(m);
    scratch.resize(m);
  }
  // first leaf whose max reaches lo (maxes are non-decreasing)
  uint32_t a = 0, b = n;
  while (a < b) {
    uint32_t mid = (a + b) >> 1;
    if (pts.leafMax(mid) < lo) a = mid + 1;
    else b = mid;
  }
  for (uint32_t leaf = a; leaf < n && pts.leafMin(leaf) <= hi; leaf++) {
    uint16_t count = pts.decodeLeafInto(leaf, std::span<int64_t>(vals.data(), m), std::span<uint32_t>(ids.data(), m),
                                        std::span<uint32_t>(scratch.data(), m));
    bool whole = pts.leafMin(leaf) >= lo && pts.leafMax(leaf) <= hi;
    for (uint16_t j = 0; j < count; j++) {
      if (!whole && (vals[j] < lo || vals[j] > hi)) continue;
      uint32_t d = ids[j];
      if ((int32_t)d < max_doc) out[d >> 6] |= 1ULL << (d & 63);
    }
  }
}

int32_t popcount(const uint64_t* bits, int32_t max_doc) {
  int64_t card = 0;
  size_t words = FixedBitSet::sizeInWords(max_doc);
  for (size_t w = 0; w < words; w++) card += std::popcount(bits[w]);
  return (int32_t)card;
}

}  // namespace

extern "C" {

int32_t lxl_column_ord_counts_sparse(lxl_reader* r, const char* name, int32_t name_len, const uint64_t* matches,
                                     const int32_t* match_docs, int32_t num_matches, int32_t max_doc,
                                     int64_t n_ords, int32_t* ords,
                                     int32_t* counts, int32_t cap, int32_t* missing) {
  return guarded([&]() -> int32_t {
    *missing = 0;
    if (num_matches == 0) return 0;
    // a per-thread dense counter, cleared through the touched list after each call
    thread_local std::vector<int32_t> tlDense;
    thread_local std::vector<int32_t> tlTouched;
    auto& dense = tlDense;  // one TLS lookup per call, not per doc
    auto& touched = tlTouched;
    if ((int64_t)dense.size() < n_ords) dense.resize((size_t)n_ords, 0);
    touched.clear();
    try {
      scanColumn(r, name, name_len, matches, match_docs, num_matches, max_doc, [&](int32_t, std::span<const int64_t> v) {
        if (v.empty()) {
          (*missing)++;
          return;
        }
        for (int64_t ord : v) {
          if (ord < 0 || ord >= n_ords) throw std::invalid_argument("lxl: ordinal out of range");
          if (dense[(size_t)ord]++ == 0) touched.push_back((int32_t)ord);
        }
      });
    } catch (...) {
      for (int32_t o : touched) dense[(size_t)o] = 0;
      throw;
    }
    int32_t n = (int32_t)touched.size();
    if (n <= cap) {
      std::sort(touched.begin(), touched.end());
      for (int32_t i = 0; i < n; i++) {
        ords[i] = touched[(size_t)i];
        counts[i] = dense[(size_t)touched[(size_t)i]];
      }
    }
    for (int32_t o : touched) dense[(size_t)o] = 0;
    return n;  // > cap: the caller retries with room for n
  });
}

namespace {

// A sorted dictionary read in place: term ord's bytes are [ends(ord - 1), ends(ord)).
struct JoinDict {
  const char* bytes = nullptr;
  std::optional<MonoReader> ends;
  int64_t count = 0;

  JoinDict(lxl_reader* r, const char* name) {
    auto info = findField(*r->postings, std::string_view(name));
    if (!info) throw std::runtime_error("lxl: no such dictionary");
    const auto* column = info->bytesColumn();
    if (!column || !column->endOffsets) throw std::runtime_error("lxl: dictionary has no bytes");
    count = info->numValues;
    bytes = r->postings->core().slice(column->values).data();
    ends.emplace(r->postings->core(), column->endOffsets, info->numValues, info->name);
  }

  std::string_view term(int64_t ord) const {
    auto [start, end] = ends->valuesAt(ord);
    return std::string_view(bytes + start, (size_t)(end - start));
  }
};

// Every doc of max_doc, as match words for forEachMatch.
const uint64_t* allDocs(int32_t max_doc) {
  thread_local std::vector<uint64_t> tlAll;
  size_t words = FixedBitSet::sizeInWords(max_doc);
  if (tlAll.size() < words) tlAll.assign(words, ~0ULL);
  return tlAll.data();
}

}  // namespace

int32_t lxl_join_sorted(int32_t n, lxl_reader* const* stores, const int32_t* max_docs,
                        const char* const* from_cols, const char* const* from_dicts,
                        const uint64_t* const* from_matches, const int32_t* from_counts,
                        const char* const* to_cols, const char* const* to_dicts,
                        const uint64_t* const* to_live, uint64_t* const* out, int64_t* total) {
  return guarded([&]() -> int32_t {
    *total = 0;
    // 1. the from docs' values, as terms (byte order, as the dictionaries sort them)
    std::vector<std::string_view> terms;
    std::vector<uint64_t> seen;
    for (int32_t i = 0; i < n; i++) {
      if (stores[i] == nullptr || from_cols[i] == nullptr || from_matches[i] == nullptr || from_counts[i] == 0) continue;
      JoinDict dict(stores[i], from_dicts[i]);
      seen.assign(FixedBitSet::sizeInWords((int32_t)std::min<int64_t>(dict.count, INT32_MAX)) + 1, 0);
      scanColumn(stores[i], from_cols[i], (int32_t)std::strlen(from_cols[i]), from_matches[i], from_counts[i],
                 max_docs[i], [&](int32_t, std::span<const int64_t> v) {
                   for (int64_t ord : v) {
                     if (ord < 0 || ord >= dict.count) throw std::invalid_argument("lxl: ordinal out of range");
                     uint64_t bit = 1ULL << (ord & 63);
                     if ((seen[(size_t)ord >> 6] & bit) == 0) {
                       seen[(size_t)ord >> 6] |= bit;
                       terms.push_back(dict.term(ord));
                     }
                   }
                 });
    }
    if (terms.empty()) return 0;
    std::sort(terms.begin(), terms.end());
    terms.erase(std::unique(terms.begin(), terms.end()), terms.end());

    // 2. per segment: those terms' ords in its to-dictionary, then every doc whose value is one
    std::vector<uint64_t> ords;
    for (int32_t i = 0; i < n; i++) {
      if (stores[i] == nullptr || to_cols[i] == nullptr) continue;
      JoinDict dict(stores[i], to_dicts[i]);
      if (dict.count == 0) continue;
      ords.assign(FixedBitSet::sizeInWords((int32_t)std::min<int64_t>(dict.count, INT32_MAX)) + 1, 0);
      bool any = false;
      double log2Count = std::log2((double)dict.count + 1);
      if ((double)terms.size() * log2Count < (double)dict.count) {
        // few terms: binary search each
        for (std::string_view t : terms) {
          int64_t lo = 0, hi = dict.count;
          while (lo < hi) {
            int64_t mid = lo + (hi - lo) / 2;
            if (dict.term(mid) < t) lo = mid + 1;
            else hi = mid;
          }
          if (lo < dict.count && dict.term(lo) == t) {
            ords[(size_t)lo >> 6] |= 1ULL << (lo & 63);
            any = true;
          }
        }
      } else {
        // many terms: one merge walk over the dictionary
        size_t ti = 0;
        for (int64_t o = 0; o < dict.count && ti < terms.size(); o++) {
          std::string_view d = dict.term(o);
          while (ti < terms.size() && terms[ti] < d) ti++;
          if (ti < terms.size() && terms[ti] == d) {
            ords[(size_t)o >> 6] |= 1ULL << (o & 63);
            any = true;
            ti++;
          }
        }
      }
      if (!any) continue;
      const uint64_t* live = to_live[i] != nullptr ? to_live[i] : allDocs(max_docs[i]);
      int32_t numLive = to_live[i] != nullptr ? popcount(live, max_docs[i]) : max_docs[i];
      uint64_t* o = out[i];
      int64_t found = 0;
      scanColumn(stores[i], to_cols[i], (int32_t)std::strlen(to_cols[i]), live, numLive, max_docs[i],
                 [&](int32_t d, std::span<const int64_t> v) {
                   for (int64_t ord : v) {
                     if (ord >= 0 && ord < dict.count && (ords[(size_t)ord >> 6] >> (ord & 63) & 1)) {
                       o[(size_t)d >> 6] |= 1ULL << (d & 63);
                       found++;
                       return;
                     }
                   }
                 });
      *total += found;
    }
    return 0;
  });
}

namespace {

// One value of lxl_column_value_counts (layout shared with the Java side).
struct ValueCount {
  int64_t value;
  int32_t count;
  int32_t first;
};
static_assert(sizeof(ValueCount) == 16);

thread_local std::vector<ValueCount> tlValueCounts;  // the last result of the calling thread

}  // namespace

int32_t lxl_column_value_counts(lxl_reader* r, const char* name, int32_t name_len, const uint64_t* matches,
                                const int32_t* docs, int32_t num_matches, int32_t max_doc, int32_t sample,
                                const void** out, int32_t* missing) {
  return guarded([&]() -> int32_t {
    auto& entries = tlValueCounts;
    entries.clear();
    *missing = 0;
    *out = entries.data();
    if (num_matches == 0) return 0;
    // Counted in a hash map, until more than half of the first `sample` docs with a value add a
    // new one: then each doc's values are listed in doc order, a repeat of the value just listed
    // counted into it. Callers merge the repeats left; sorting them out here would cost more than
    // a mostly distinct list can save.
    boost::unordered_flat_map<int64_t, std::pair<int32_t, int32_t>> byValue;  // count, first doc
    bool listing = false;
    int64_t seen = 0;
    scanColumn(r, name, name_len, matches, docs, num_matches, max_doc, [&](int32_t d, std::span<const int64_t> v) {
      if (v.empty()) {
        (*missing)++;
        return;
      }
      for (size_t i = 0; i < v.size(); i++) {
        if (i > 0 && v[i] == v[i - 1]) continue;  // a doc counts once per value (values are sorted)
        if (listing) {
          if (!entries.empty() && entries.back().value == v[i]) {
            entries.back().count++;
          } else {
            entries.push_back({v[i], 1, d});
          }
        } else {
          auto [it, inserted] = byValue.try_emplace(v[i], 0, d);
          it->second.first++;
        }
      }
      if (++seen == sample && byValue.size() * 2 > (size_t)seen) {
        listing = true;
        entries.reserve((size_t)num_matches);
        for (auto& [x, cd] : byValue) entries.push_back({x, cd.first, cd.second});
        byValue = {};
      }
    });
    if (!listing) {
      entries.reserve(byValue.size());
      for (auto& [x, cd] : byValue) entries.push_back({x, cd.first, cd.second});
    }
    *out = entries.data();
    return (int32_t)entries.size();
  });
}

void lxl_value_counts_release(void) { std::vector<ValueCount>().swap(tlValueCounts); }

int32_t lxl_column_range_counts(lxl_reader* r, const char* name, int32_t name_len, int32_t kind,
                                const uint64_t* matches, int32_t num_matches, int32_t max_doc, int32_t n,
                                const int64_t* los, const int64_t* his, int32_t* counts) {
  return guarded([&]() -> int32_t {
    if (num_matches == 0) return 0;
    scanColumn(r, name, name_len, matches, num_matches, max_doc, [&](int32_t, std::span<const int64_t> v) {
      if (v.empty()) return;
      for (int32_t i = 0; i < n; i++) {
        for (int64_t x : v) {
          int64_t key = sortKey(kind, x);
          if (key >= los[i] && key <= his[i]) {
            counts[i]++;  // a doc counts once per range
            break;
          }
        }
      }
    });
    return 0;
  });
}

lxl_points* lxl_points_new(lxl_reader* r, const char* name, int32_t name_len, int64_t* info) {
  return guardedPtr<lxl_points>([&]() -> lxl_points* {
    auto fi = findField(*r->postings, std::string_view(name, (size_t)name_len));
    if (!fi || fi->points() == nullptr) throw std::runtime_error("lxl: no such points field");
    auto p = std::make_unique<lxl_points>();
    p->pts = std::make_unique<PointsReader>(*r->postings, *fi);
    info[0] = p->pts->leafCount();
    info[1] = (int64_t)p->pts->pointCount();
    info[2] = p->pts->maxPointsPerLeaf();
    return p.release();
  });
}

void lxl_points_free(lxl_points* p) { delete p; }

int32_t lxl_points_bounds(lxl_points* p, int64_t* mins, int64_t* maxs) {
  return guarded([&] {
    uint32_t n = p->pts->leafCount();
    for (uint32_t i = 0; i < n; i++) {
      mins[i] = p->pts->leafMin(i);
      maxs[i] = p->pts->leafMax(i);
    }
    return (int32_t)n;
  });
}

int32_t lxl_points_leaf(lxl_points* p, int32_t leaf, int32_t* docs, int64_t* values) {
  return guarded([&] {
    thread_local std::vector<int64_t> tlVals;
    thread_local std::vector<uint32_t> tlIds, tlScratch;
    auto& vals = tlVals;
    auto& ids = tlIds;
    auto& scratch = tlScratch;
    size_t m = p->pts->maxPointsPerLeaf();
    if (vals.size() < m) {
      vals.resize(m);
      ids.resize(m);
      scratch.resize(m);
    }
    uint16_t count = p->pts->decodeLeafInto((uint32_t)leaf, std::span<int64_t>(vals.data(), m),
                                            std::span<uint32_t>(ids.data(), m),
                                            std::span<uint32_t>(scratch.data(), m));
    std::memcpy(docs, ids.data(), (size_t)count * sizeof(int32_t));
    if (values != nullptr) std::memcpy(values, vals.data(), (size_t)count * sizeof(int64_t));
    return (int32_t)count;
  });
}

// Sets, in out (maxDoc bits, zeroed by the caller), every doc with a value in [lo, hi]; returns
// the number of docs set. Leaves are value-sorted with min/max fences: leaves inside the range are
// taken whole, the boundary leaves value by value.
int32_t lxl_points_range(lxl_points* p, int64_t lo, int64_t hi, int32_t max_doc, uint64_t* out) {
  return guarded([&] {
    pointsFill(*p->pts, lo, hi, max_doc, out);
    return popcount(out, max_doc);
  });
}

int32_t lxl_points_set(lxl_points* p, const int64_t* values, int32_t n, int32_t max_doc, uint64_t* out) {
  return guarded([&] {
    for (int32_t i = 0; i < n; i++) pointsFill(*p->pts, values[i], values[i], max_doc, out);
    return popcount(out, max_doc);
  });
}

}  // extern "C"

// ---- native string fields (inverter mode) -----------------------------------------------------

extern "C" {

int32_t lxl_writer_string_field(lxl_writer* w, const char* name, int32_t len) {
  return guarded([&] {
    if (!w->inverter) return fail("lxl: not an inverter writer");
    std::string_view n(name, (size_t)len);
    for (size_t i = 0; i < w->strs.size(); i++) {
      if (w->strs[i]->name == n) return (int32_t)i;
    }
    auto sb = std::make_unique<StrBuf>();
    sb->name.assign(n);
    w->strs.push_back(std::move(sb));
    return (int32_t)w->strs.size() - 1;
  });
}

int32_t lxl_writer_add_strings(lxl_writer* w, int32_t n, const int32_t* docs, const int32_t* ords, const uint8_t* bytes,
                               const int64_t* offsets) {
  return guarded([&] {
    for (int32_t i = 0; i < n; i++) {
      int32_t ord = ords[i];
      if (ord < 0 || (size_t)ord >= w->strs.size()) return fail("lxl: bad string field ordinal");
      w->strs[(size_t)ord]->add(docs[i], std::string_view((const char*)bytes + offsets[i],
                                                           (size_t)(offsets[i + 1] - offsets[i])));
    }
    return 0;
  });
}

int32_t lxl_writer_strings_dv(lxl_writer* dst, const char* column, int32_t column_len, const char* dict,
                              int32_t dict_len, lxl_writer* src, int32_t ord, int32_t multi, int64_t* stats) {
  return guarded([&] {
    if (ord < 0 || (size_t)ord >= src->strs.size()) return fail("lxl: bad string field ordinal");
    StrBuf& sb = *src->strs[(size_t)ord];
    stats[0] = stats[1] = stats[2] = 0;
    if (sb.docs.empty()) return 0;
    sb.sort();
    std::vector<int32_t> docs, counts, ranks;
    std::vector<int64_t> values;
    size_t n = sb.docs.size();
    for (size_t i = 0; i < n;) {
      int32_t d = sb.docs[i];
      ranks.clear();
      for (; i < n && sb.docs[i] == d; i++) ranks.push_back(sb.rank[(size_t)sb.vals[i]]);
      if (multi) {
        std::sort(ranks.begin(), ranks.end());
        ranks.erase(std::unique(ranks.begin(), ranks.end()), ranks.end());
        counts.push_back((int32_t)ranks.size());
      } else {
        ranks.resize(1);  // single-valued: a doc's first value (callers reject documents with more)
      }
      docs.push_back(d);
      values.insert(values.end(), ranks.begin(), ranks.end());
    }
    writeNumeric(dst, std::string_view(column, (size_t)column_len), (int32_t)docs.size(), docs.data(),
                 multi ? counts.data() : nullptr, values.data());
    std::string bytes;
    bytes.reserve(sb.termBytes);
    std::vector<int64_t> offs(sb.terms.size() + 1, 0);
    for (size_t r = 0; r < sb.byRank.size(); r++) {
      bytes.append(sb.terms[(size_t)sb.byRank[r]]);
      offs[r + 1] = (int64_t)bytes.size();
    }
    writeDict(dst, std::string_view(dict, (size_t)dict_len), (int64_t)sb.terms.size(), bytes.data(), offs.data());
    stats[0] = (int64_t)docs.size();
    stats[1] = (int64_t)values.size();
    stats[2] = (int64_t)sb.terms.size();
    return 0;
  });
}

int32_t lxl_writer_strings_postings(lxl_writer* w, int32_t ord) {
  return guarded([&] {
    if (ord < 0 || (size_t)ord >= w->strs.size()) return fail("lxl: bad string field ordinal");
    if (w->tw) return fail("lxl: previous field not ended");
    StrBuf& sb = *w->strs[(size_t)ord];
    if (sb.docs.empty()) return 0;
    sb.sort();
    size_t numTerms = sb.terms.size(), n = sb.docs.size();
    for (auto t : sb.terms) {
      if (t.size() > LXL_MAX_TERM) {
        lastError = "lxl: a value of string field \"" + sb.name + "\" is longer than 255 bytes";
        return -1;
      }
    }
    // the docs of each term, in term order (counting sort; docs stay ascending)
    std::vector<int64_t> start(numTerms + 1, 0);
    for (size_t i = 0; i < n; i++) start[(size_t)sb.rank[(size_t)sb.vals[i]] + 1]++;
    for (size_t r = 0; r < numTerms; r++) start[r + 1] += start[r];
    std::vector<int64_t> fill(start.begin(), start.end() - 1);
    std::vector<int32_t> byTerm(n);
    for (size_t i = 0; i < n; i++) byTerm[(size_t)fill[(size_t)sb.rank[(size_t)sb.vals[i]]]++] = sb.docs[i];

    auto& fi = w->pw->addField(SpaceOrdinal::ROOT, sb.name);
    fi.header.type = FieldType::STRING;
    fi.header.flags = FieldType::INDEX_DOCS;
    TextWriter tw(*w->pw);
    tw.startField(SpaceOrdinal::ROOT, fi);
    std::array<char, PackedTerm::MAX_BYTES> buf;
    for (size_t r = 0; r < numTerms; r++) {
      auto term = packTerm(buf, sb.terms[(size_t)sb.byRank[r]]);
      tw.startTerm(term);
      int32_t last = -1;
      for (int64_t k = start[r]; k < start[r + 1]; k++) {
        int32_t d = byTerm[(size_t)k];
        if (d != last) {
          tw.addDoc(d, 1);
          last = d;
        }
      }
      tw.endTerm(term);
    }
    auto terms = tw.endField();
    int32_t docCount = 0;
    int32_t maxDoc = w->pw->getMaxDoc(SpaceOrdinal::ROOT);
    std::vector<uint64_t> withDocs((size_t)(maxDoc + 63) / 64);
    for (size_t i = 0; i < n; i++) {
      int32_t d = sb.docs[i];
      if (i != 0 && d == sb.docs[i - 1]) continue;
      withDocs[(size_t)d >> 6] |= 1ULL << (d & 63);
      docCount++;
    }
    if (docCount > 0) {
      fi.setPostings(std::move(terms));
      auto& pool = MemPool::threadLocal();
      fi.setPresence(PresenceWriter::write(pool, *w->pw, SpaceOrdinal::ROOT, docCount, [&](auto&& accept) {
        for (int32_t d = 0; d < maxDoc; d++) {
          if (withDocs[(size_t)d >> 6] & (1ULL << (d & 63))) accept(d);
        }
      }));
    }
    return docCount;
  });
}

}  // extern "C"

// ---- JSON facet collection ---------------------------------------------------------------------
//
// Floating point here must round as Java does: no fused multiply-adds (GCC contracts a += v * v
// into one by default, which rounds once instead of twice).
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC optimize("fp-contract=off")
#endif
//
// One pass over a segment's matching docs that does what Solr's JSON facet processors do per doc:
// map the doc to slots (one slot, its ordinals, or the numeric ranges holding a value), count it per
// slot, and update each aggregation's per-slot accumulators with the exact rules of the Solr slot
// accumulator it stands for, in doc order (so even double sums are bit-identical).

namespace {

enum FacetGroup : int32_t { GROUP_SLOT = 0, GROUP_ORDS = 1, GROUP_RANGES = 2 };
enum FacetValueType : int32_t { VT_INT = 0, VT_LONG = 1, VT_FLOAT = 2, VT_DOUBLE = 3 };
enum FacetOp : int32_t {
  OP_SUM = 0,       // result += doubleVal (0 when missing)
  OP_SUMSQ = 1,     // result += doubleVal * doubleVal
  OP_AVG = 2,       // if exists: result += doubleVal, counts++
  OP_MIN_D = 3,     // if exists: Double.compare min, NaN = unset
  OP_MAX_D = 4,
  OP_MIN_L = 5,     // if exists: long min, unset per the exists bits
  OP_MAX_L = 6,
  OP_MIN_DATE = 7,  // if exists: long min, Long.MIN_VALUE = unset
  OP_MAX_DATE = 8,
  OP_COUNT = 9,     // if exists: result++
  OP_MISSING = 10,  // if !exists: result++
  OP_VARIANCE = 11  // if exists: counts++, result += v * v, sum += v
};

// Java's Double.compare: numeric order, -0.0 < 0.0, NaN (any) above everything and equal to itself.
inline int javaDoubleCompare(double a, double b) {
  if (a < b) return -1;
  if (a > b) return 1;
  int64_t x = std::isnan(a) ? (int64_t)0x7ff8000000000000LL : std::bit_cast<int64_t>(a);
  int64_t y = std::isnan(b) ? (int64_t)0x7ff8000000000000LL : std::bit_cast<int64_t>(b);
  return x == y ? 0 : (x < y ? -1 : 1);
}

// The value Solr's numeric field sources read from a raw doc value.
inline double doubleValue(int32_t type, int64_t raw) {
  switch (type) {
    case VT_INT: return (double)(int32_t)raw;
    case VT_LONG: return (double)raw;
    case VT_FLOAT: return (double)std::bit_cast<float>((int32_t)raw);
    default: return std::bit_cast<double>(raw);
  }
}

inline int64_t longValue(int32_t type, int64_t raw) { return type == VT_INT ? (int64_t)(int32_t)raw : raw; }

// A single-valued column read at ascending (possibly repeated) docs, a batch at a time.
struct ValueCursor {
  virtual ~ValueCursor() = default;
  // raw[i], has[i]: the value of docs[i] and whether it has one
  virtual void fill(const std::pair<int32_t, int32_t>* pairs, size_t n, int64_t* raw, uint8_t* has) = 0;
};

template <typename It>
struct ValueCursorOf final : ValueCursor {
  IntColReader col;
  It it;
  int32_t cur = -1;

  bool dense;  // every doc has a value: a doc's value rank is the doc

  ValueCursorOf(PostingsReader& pr, const DecodedFieldRecord& fi, int32_t maxDoc)
      : col(pr, fi), it(col), dense(col.docsWithField() >= maxDoc) {
    if (col.multiValued()) throw std::invalid_argument("lxl: aggregations need a single-valued column");
  }

  void fill(const std::pair<int32_t, int32_t>* pairs, size_t n, int64_t* raw, uint8_t* has) override {
    if (dense) {
      auto& values = it.values();
      for (size_t i = 0; i < n; i++) {
        raw[i] = values.valueAt(pairs[i].first);
        has[i] = 1;
      }
      return;
    }
    int32_t last = -1;
    int64_t lastRaw = 0;
    uint8_t lastHas = 0;
    for (size_t i = 0; i < n; i++) {
      int32_t d = pairs[i].first;
      if (d != last) {  // repeated docs (several slots) read once
        if (cur < d) cur = it.advance(d);
        lastHas = cur == d;
        lastRaw = lastHas ? it.value() : 0;
        last = d;
      }
      raw[i] = lastRaw;
      has[i] = lastHas;
    }
  }
};

struct FacetAgg {
  int32_t op;
  int32_t type;
  std::unique_ptr<ValueCursor> cursor;  // null: the field has no values in this segment
  double* d0;
  double* d1;
  int64_t* l0;
  int32_t* i0;
  uint64_t* bits;

  // Applies the batch's (doc, slot) pairs in order; raw/has: scratch for the batch's values.
  void apply(const std::pair<int32_t, int32_t>* pairs, size_t n, int64_t* raw, uint8_t* has) {
    if (cursor) {
      cursor->fill(pairs, n, raw, has);
    } else {
      std::fill(raw, raw + n, (int64_t)0);
      std::fill(has, has + n, (uint8_t)0);
    }
    switch (type) {
      case VT_INT: applyTyped<VT_INT>(pairs, n, raw, has); break;
      case VT_LONG: applyTyped<VT_LONG>(pairs, n, raw, has); break;
      case VT_FLOAT: applyTyped<VT_FLOAT>(pairs, n, raw, has); break;
      case VT_DOUBLE: applyTyped<VT_DOUBLE>(pairs, n, raw, has); break;
      default: throw std::invalid_argument("lxl: unknown value type");
    }
  }

  template <int32_t T>
  void applyTyped(const std::pair<int32_t, int32_t>* pairs, size_t n, const int64_t* raw, const uint8_t* has) {
    switch (op) {
      case OP_SUM:
        for (size_t i = 0; i < n; i++) d0[pairs[i].second] += has[i] ? doubleValue(T, raw[i]) : 0.0;
        break;
      case OP_SUMSQ:
        for (size_t i = 0; i < n; i++) {
          double v = has[i] ? doubleValue(T, raw[i]) : 0.0;
          d0[pairs[i].second] += v * v;
        }
        break;
      case OP_AVG:
        for (size_t i = 0; i < n; i++) {
          if (!has[i]) continue;
          int32_t s = pairs[i].second;
          d0[s] += doubleValue(T, raw[i]);
          i0[s] += 1;
        }
        break;
      case OP_MIN_D:
      case OP_MAX_D: {
        int mm = op == OP_MIN_D ? 1 : -1;
        for (size_t i = 0; i < n; i++) {
          if (!has[i]) continue;
          int32_t s = pairs[i].second;
          double v = doubleValue(T, raw[i]), cur = d0[s];
          if (javaDoubleCompare(v, cur) * mm < 0 || std::isnan(cur)) d0[s] = v;
        }
        break;
      }
      case OP_MIN_L:
      case OP_MAX_L: {
        int mm = op == OP_MIN_L ? 1 : -1;
        for (size_t i = 0; i < n; i++) {
          if (!has[i]) continue;
          int32_t s = pairs[i].second;
          int64_t v = longValue(T, raw[i]), cur = l0[s];
          uint64_t bit = 1ULL << (s & 63);
          if (cur == 0 && (bits[s >> 6] & bit) == 0) {
            bits[s >> 6] |= bit;
            l0[s] = v;
          } else if ((v < cur ? -1 : (v > cur ? 1 : 0)) * mm < 0) {
            l0[s] = v;
          }
        }
        break;
      }
      case OP_MIN_DATE:
      case OP_MAX_DATE: {
        int mm = op == OP_MIN_DATE ? 1 : -1;
        for (size_t i = 0; i < n; i++) {
          if (!has[i]) continue;
          int32_t s = pairs[i].second;
          int64_t v = longValue(T, raw[i]), cur = l0[s];
          if ((v < cur ? -1 : (v > cur ? 1 : 0)) * mm < 0 || cur == std::numeric_limits<int64_t>::min()) l0[s] = v;
        }
        break;
      }
      case OP_COUNT:
        for (size_t i = 0; i < n; i++) l0[pairs[i].second] += has[i];
        break;
      case OP_MISSING:
        for (size_t i = 0; i < n; i++) l0[pairs[i].second] += 1 - has[i];
        break;
      case OP_VARIANCE:
        for (size_t i = 0; i < n; i++) {
          if (!has[i]) continue;
          int32_t s = pairs[i].second;
          double v = doubleValue(T, raw[i]);
          i0[s]++;
          d0[s] += v * v;
          d1[s] += v;
        }
        break;
      default: throw std::invalid_argument("lxl: unknown facet aggregation");
    }
  }
};

}  // namespace

extern "C" {

int32_t lxl_facet_collect(lxl_reader* r, const uint64_t* matches, const int32_t* docs, int32_t num_matches,
                          int32_t max_doc, int32_t group, const char* gname, int32_t gname_len, int32_t slot,
                          const int32_t* ord_slots, int64_t n_ords, int32_t range_kind, int32_t n_ranges,
                          const int64_t* los, const int64_t* his, int64_t* counts, int32_t n_aggs, const char* names,
                          const int32_t* name_offs, const int32_t* ops, const int32_t* types, double* const* d0,
                          double* const* d1, int64_t* const* l0, int32_t* const* i0, uint64_t* const* bits) {
  return guarded([&]() -> int32_t {
    if (num_matches == 0) return 0;
    // decoding single values pays off below about 8 matches per 128-value frame, as for scanColumn
    bool sparse = (int64_t)num_matches * 16 < max_doc;
    std::vector<FacetAgg> aggs((size_t)n_aggs);
    for (int32_t a = 0; a < n_aggs; a++) {
      FacetAgg& g = aggs[(size_t)a];
      g.op = ops[a];
      g.type = types[a];
      g.d0 = d0[a];
      g.d1 = d1[a];
      g.l0 = l0[a];
      g.i0 = i0[a];
      g.bits = bits[a];
      auto info = findField(*r->postings,
                            std::string_view(names + name_offs[a], (size_t)(name_offs[a + 1] - name_offs[a])));
      if (!info) continue;  // no values in this segment
      if (sparse) {
        g.cursor = std::make_unique<ValueCursorOf<IntColReader::SparseIterator>>(*r->postings, *info, max_doc);
      } else {
        g.cursor = std::make_unique<ValueCursorOf<IntColReader::BulkIterator>>(*r->postings, *info, max_doc);
      }
    }
    // (doc, slot) pairs in doc order, applied in batches (thread-locals bound once: each access
    // to one costs a TLS lookup in a shared library)
    thread_local std::vector<std::pair<int32_t, int32_t>> tlPairs;
    thread_local std::vector<int64_t> tlRaw;
    thread_local std::vector<uint8_t> tlHas;
    auto& pairs = tlPairs;
    auto& raw = tlRaw;
    auto& has = tlHas;
    pairs.clear();
    bool countOnly = aggs.empty();
    auto flush = [&] {
      size_t n = pairs.size();
      if (n == 0) return;
      if (counts) {
        for (size_t i = 0; i < n; i++) counts[pairs[i].second]++;
      }
      if (!aggs.empty()) {
        if (raw.size() < n) {
          raw.resize(n);
          has.resize(n);
        }
        // each aggregation's accumulators are its own: applying one at a time keeps every
        // (aggregation, slot)'s updates in doc order
        for (FacetAgg& g : aggs) g.apply(pairs.data(), n, raw.data(), has.data());
      }
      pairs.clear();
    };
    auto add = [&](int32_t d, int32_t s) {
      if (countOnly) {  // nothing to aggregate: count straight away
        if (counts) counts[s]++;
        return;
      }
      pairs.emplace_back(d, s);
      if (pairs.size() >= 65536) flush();
    };
    if (group == GROUP_SLOT && docs != nullptr) {
      for (int32_t i = 0; i < num_matches; i++) add(docs[i], slot);
    } else if (group == GROUP_SLOT) {
      size_t words = FixedBitSet::sizeInWords(max_doc);
      for (size_t w = 0; w < words; w++) {
        uint64_t word = matches[w];
        while (word != 0) {
          int32_t d = (int32_t)(w << 6) + std::countr_zero(word);
          word &= word - 1;
          if (d >= max_doc) break;
          add(d, slot);
        }
      }
    } else if (group == GROUP_ORDS) {
      if (findField(*r->postings, std::string_view(gname, (size_t)gname_len))) {
        scanColumn(r, gname, gname_len, matches, docs, num_matches, max_doc, [&](int32_t d, std::span<const int64_t> v) {
          for (int64_t ord : v) {
            if (ord < 0 || ord >= n_ords) throw std::invalid_argument("lxl: ordinal out of range");
            int32_t s = ord_slots[ord];
            if (s >= 0) add(d, s);
          }
        });
      }
    } else if (group == GROUP_RANGES) {
      // Disjoint ranges in ascending order (a range facet's buckets): a single value's range is the
      // last one starting at or below it, found by binary search instead of testing every range.
      bool ascending = n_ranges > 0;
      for (int32_t i = 0; i < n_ranges && ascending; i++) {
        ascending = los[i] <= his[i] && (i == 0 || his[i - 1] < los[i]);
      }
      if (findField(*r->postings, std::string_view(gname, (size_t)gname_len))) {
        scanColumn(r, gname, gname_len, matches, docs, num_matches, max_doc, [&](int32_t d, std::span<const int64_t> v) {
          if (v.empty()) return;
          if (ascending && v.size() == 1) {
            int64_t key = sortKey(range_kind, v[0]);
            const int64_t* after = std::upper_bound(los, los + n_ranges, key);
            if (after != los) {
              int32_t i = (int32_t)(after - los) - 1;
              if (key <= his[i]) add(d, i);
            }
            return;
          }
          for (int32_t i = 0; i < n_ranges; i++) {
            for (int64_t x : v) {
              int64_t key = sortKey(range_kind, x);
              if (key >= los[i] && key <= his[i]) {
                add(d, i);  // a doc goes to a range once
                break;
              }
            }
          }
        });
      }
    } else {
      throw std::invalid_argument("lxl: unknown facet grouping");
    }
    flush();
    return 0;
  });
}

}  // extern "C"

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC pop_options
#endif
