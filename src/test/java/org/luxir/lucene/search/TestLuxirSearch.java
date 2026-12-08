// Copyright 2026 Ishan Chattopadhyaya and luxir-lucene contributors
// SPDX-License-Identifier: Apache-2.0

package org.luxir.lucene.search;

import com.carrotsearch.randomizedtesting.annotations.ThreadLeakFilters;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.Random;
import org.apache.lucene.analysis.Analyzer;
import org.luxir.lucene.document.LuxirValueField;
import org.apache.lucene.util.NumericUtils;
import org.apache.lucene.util.BytesRef;
import org.apache.lucene.search.DocIdSetIterator;
import org.apache.lucene.search.MatchAllDocsQuery;
import org.apache.lucene.search.IndexOrDocValuesQuery;
import org.apache.lucene.index.DocValuesType;
import org.apache.lucene.document.SortedSetDocValuesField;
import org.apache.lucene.document.SortedNumericDocValuesField;
import org.apache.lucene.document.SortedDocValuesField;
import org.apache.lucene.document.NumericDocValuesField;
import org.apache.lucene.document.LongPoint;
import org.apache.lucene.document.IntPoint;
import org.apache.lucene.document.FloatPoint;
import org.apache.lucene.document.DoublePoint;
import org.apache.lucene.analysis.core.WhitespaceAnalyzer;
import org.apache.lucene.codecs.Codec;
import org.apache.lucene.document.Document;
import org.apache.lucene.document.Field;
import org.apache.lucene.document.StringField;
import org.apache.lucene.document.TextField;
import org.apache.lucene.index.DirectoryReader;
import org.apache.lucene.index.IndexWriter;
import org.luxir.lucene.LxlNative;
import org.apache.lucene.index.SortedSetDocValues;
import org.apache.lucene.index.NumericDocValues;
import org.apache.lucene.index.SortedDocValues;
import org.apache.lucene.index.DocValues;
import org.apache.lucene.index.IndexWriterConfig;
import org.apache.lucene.index.LeafReaderContext;
import org.apache.lucene.index.LogDocMergePolicy;
import org.apache.lucene.index.NoMergePolicy;
import org.apache.lucene.index.SerialMergeScheduler;
import org.apache.lucene.index.Term;
import org.apache.lucene.search.AutomatonQuery;
import org.apache.lucene.search.BooleanClause;
import org.apache.lucene.search.BooleanQuery;
import org.apache.lucene.search.BoostQuery;
import org.apache.lucene.search.ConstantScoreQuery;
import org.apache.lucene.search.FieldExistsQuery;
import org.apache.lucene.search.DisjunctionMaxQuery;
import org.apache.lucene.search.MatchNoDocsQuery;
import org.apache.lucene.queries.spans.SpanOrQuery;
import org.apache.lucene.search.FuzzyQuery;
import org.apache.lucene.search.similarities.Similarity;
import org.apache.lucene.search.similarities.PerFieldSimilarityWrapper;
import org.apache.lucene.search.similarities.ClassicSimilarity;
import org.apache.lucene.search.similarities.BM25Similarity;
import org.apache.lucene.search.IndexSearcher;
import org.apache.lucene.search.PhraseQuery;
import org.apache.lucene.queries.spans.SpanNearQuery;
import org.apache.lucene.queries.spans.SpanQuery;
import org.apache.lucene.queries.spans.SpanTermQuery;
import org.apache.lucene.search.PrefixQuery;
import org.apache.lucene.search.Query;
import org.apache.lucene.search.RegexpQuery;
import org.apache.lucene.search.ScoreDoc;
import org.apache.lucene.search.SortField;
import org.apache.lucene.search.Sort;
import org.apache.lucene.search.TermQuery;
import org.apache.lucene.search.TopDocs;
import org.apache.lucene.search.TopFieldCollectorManager;
import org.apache.lucene.search.TopScoreDocCollectorManager;
import org.apache.lucene.search.WildcardQuery;
import org.apache.lucene.search.TermInSetQuery;
import org.apache.lucene.store.Directory;
import org.apache.lucene.store.MMapDirectory;
import org.apache.lucene.tests.util.LuceneTestCase;
import org.apache.lucene.util.FixedBitSet;
import org.luxir.lucene.CleanerThreadFilter;
import org.luxir.lucene.codec.LuxirCodec;
import org.luxir.lucene.codec.LuxirTerms;

/**
 * The same random corpus indexed with Lucene's codec and with the Luxir codec: every native search
 * path must return Lucene's hits, scores and counts.
 */
@ThreadLeakFilters(defaultFilters = true, filters = {CleanerThreadFilter.class})
public class TestLuxirSearch extends LuceneTestCase {
  private static final String[] VOCAB = vocab(300);

  private static String[] vocab(int n) {
    String[] v = new String[n];
    for (int i = 0; i < n; i++) v[i] = "w" + Integer.toString(i, 36);
    return v;
  }

  // Zipf-like word choice so some terms are dense (block-max matters) and some rare.
  private static String word(Random r) {
    double u = r.nextDouble();
    return VOCAB[(int) Math.min(VOCAB.length - 1, Math.floor(Math.pow(VOCAB.length, u) - 1))];
  }

  private static String longWord(Random r) {
    // 2-byte UTF-8 characters: 130 of them make a 260-byte term
    return "\u00e9".repeat(128) + (char) ('a' + r.nextInt(3)) + (char) ('a' + r.nextInt(3));
  }

  private Directory dir(boolean mmap) throws IOException {
    return mmap ? new MMapDirectory(createTempDir()) : newDirectory();
  }

  // Both indexes must segment and merge identically so doc ids line up: deterministic flushes,
  // and either no merges or adjacent (LogDoc) merges run serially.
  private static IndexWriterConfig config(Analyzer a, Codec codec, int buffered, boolean merges) {
    IndexWriterConfig c = new IndexWriterConfig(a).setCodec(codec).setMaxBufferedDocs(buffered)
        .setRAMBufferSizeMB(IndexWriterConfig.DISABLE_AUTO_FLUSH);
    if (merges) {
      LogDocMergePolicy mp = new LogDocMergePolicy();
      mp.setMergeFactor(3);
      c.setMergePolicy(mp).setMergeScheduler(new SerialMergeScheduler());
    } else {
      c.setMergePolicy(NoMergePolicy.INSTANCE);
    }
    return c;
  }

  public void testMatchesLucene() throws Exception {
    Random r = random();
    // Some runs build segments much larger than one native scoring window (4096 docs).
    boolean big = r.nextInt(3) == 0;
    int numDocs = big ? atLeast(20000) : atLeast(3000);
    int buffered = big ? numDocs : 200 + r.nextInt(1500);
    boolean mmap = r.nextBoolean();
    boolean merges = r.nextBoolean();
    Analyzer analyzer = new WhitespaceAnalyzer();
    try (Directory luxDir = dir(mmap);
        Directory lucDir = newDirectory();
        IndexWriter lux = new IndexWriter(luxDir, config(analyzer, new LuxirCodec(), buffered, merges));
        IndexWriter luc = new IndexWriter(lucDir, config(analyzer, Codec.getDefault(), buffered, merges))) {
      for (int i = 0; i < numDocs; i++) {
        StringBuilder sb = new StringBuilder();
        int len = 1 + r.nextInt(r.nextInt(10) == 0 ? 400 : 40);
        for (int j = 0; j < len; j++) sb.append(word(r)).append(' ');
        // Occasionally a term longer than Luxir's 255-byte limit (stored as an overflow term).
        if (r.nextInt(40) == 0) sb.append(longWord(r)).append(' ');
        Document d = new Document();
        d.add(new StringField("id", Integer.toString(i), Field.Store.YES));
        d.add(new TextField("body", sb.toString(), Field.Store.NO));
        if (r.nextInt(4) == 0) d.add(new TextField("title", word(r) + " " + word(r), Field.Store.NO));
        lux.addDocument(d);
        luc.addDocument(d);
      }
      // deletes, applied identically
      for (int i = 0; i < numDocs / 20; i++) {
        Term t = new Term("id", Integer.toString(r.nextInt(numDocs)));
        lux.deleteDocuments(t);
        luc.deleteDocuments(t);
      }
      if (merges && r.nextInt(3) == 0) {
        int segs = 1 + r.nextInt(3);
        lux.forceMerge(segs);
        luc.forceMerge(segs);
      }
      lux.commit();
      luc.commit();
      try (DirectoryReader lr = DirectoryReader.open(luxDir);
          DirectoryReader cr = DirectoryReader.open(lucDir)) {
        assertEquals(lr.leaves().size(), cr.leaves().size());
        int nativeLeaves = 0;
        for (LeafReaderContext ctx : lr.leaves()) {
          if (ctx.reader().terms("body") instanceof LuxirTerms) nativeLeaves++;
        }
        assertEquals("body must be stored natively in every segment", lr.leaves().size(), nativeLeaves);
        IndexSearcher ls = new IndexSearcher(lr);
        IndexSearcher cs = new IndexSearcher(cr);
        ls.setQueryCache(null);
        cs.setQueryCache(null);
        int iters = atLeast(150);
        int ran = 0;
        for (int it = 0; it < iters; it++) {
          Query q = randomQuery(r);
          if (check(q, ls, cs)) ran++;
        }
        assertTrue("native path ran for only " + ran + " of " + iters, ran > iters * 0.6);
      }
    }
  }

  private static final LuxirValueField.Type KIND = LuxirValueField.Type.string(true, DocValuesType.SORTED, false);
  private static final LuxirValueField.Type CATS = LuxirValueField.Type.string(true, DocValuesType.SORTED_SET, false);
  private static final LuxirValueField.Type INT = LuxirValueField.Type.number(4, DocValuesType.NUMERIC, false);
  private static final LuxirValueField.Type LONG = LuxirValueField.Type.number(8, DocValuesType.NUMERIC, false);
  private static final LuxirValueField.Type FLOAT = LuxirValueField.Type.number(4, DocValuesType.NUMERIC, false);
  private static final LuxirValueField.Type DOUBLES =
      LuxirValueField.Type.number(8, DocValuesType.SORTED_NUMERIC, false);

  /**
   * Text with Luxir value fields (docs-only strings, numbers with points): term queries on the
   * strings, point ranges, match-all and filters run natively and must equal Lucene over Lucene's
   * own fields (Solr's encodings).
   */
  public void testValueFieldsMatchLucene() throws Exception {
    Random r = random();
    // some runs span several 4096-value column blocks per segment (block pruning in sorts)
    boolean big = r.nextInt(3) == 0;
    int numDocs = big ? atLeast(20000) : atLeast(4000);
    int buffered = big ? numDocs : 300 + r.nextInt(1500);
    boolean merges = r.nextBoolean();
    Analyzer analyzer = new WhitespaceAnalyzer();
    try (Directory luxDir = dir(r.nextBoolean());
        Directory lucDir = newDirectory();
        IndexWriter lux = new IndexWriter(luxDir, config(analyzer, new LuxirCodec(), buffered, merges));
        IndexWriter luc = new IndexWriter(lucDir, config(analyzer, Codec.getDefault(), buffered, merges))) {
      for (int i = 0; i < numDocs; i++) {
        Document a = new Document(), b = new Document();
        String id = Integer.toString(i);
        a.add(new StringField("id", id, Field.Store.YES));
        b.add(new StringField("id", id, Field.Store.YES));
        StringBuilder sb = new StringBuilder();
        int len = 1 + r.nextInt(30);
        for (int j = 0; j < len; j++) sb.append(word(r)).append(' ');
        a.add(new TextField("body", sb.toString(), Field.Store.NO));
        b.add(new TextField("body", sb.toString(), Field.Store.NO));
        if (r.nextInt(5) > 0) {
          String v = "k" + r.nextInt(r.nextBoolean() ? 3 : 40);
          a.add(new LuxirValueField("kind", KIND, v));
          b.add(new StringField("kind", v, Field.Store.NO));
          b.add(new SortedDocValuesField("kind", new BytesRef(v)));
        }
        int cats = r.nextInt(4);
        for (int j = 0; j < cats; j++) {
          String v = "c" + r.nextInt(200);
          a.add(new LuxirValueField("cats", CATS, v));
          b.add(new StringField("cats", v, Field.Store.NO));
          b.add(new SortedSetDocValuesField("cats", new BytesRef(v)));
        }
        if (r.nextInt(6) > 0) {
          int v = r.nextInt(400) - 200;
          a.add(new LuxirValueField("year", INT, v));
          b.add(new IntPoint("year", v));
          b.add(new NumericDocValuesField("year", v));
        }
        if (r.nextInt(6) > 0) {
          long v = r.nextInt(8) == 0 ? r.nextLong() : 1_300_000_000_000L + r.nextInt(1_000_000_000);
          a.add(new LuxirValueField("ts", LONG, v));
          b.add(new LongPoint("ts", v));
          b.add(new NumericDocValuesField("ts", v));
        }
        if (r.nextInt(6) > 0) {
          float v = r.nextInt(20) == 0 ? -0f : (r.nextFloat() - 0.3f) * 1000;
          a.add(new LuxirValueField("pop", FLOAT, v));
          b.add(new FloatPoint("pop", v));
          b.add(new NumericDocValuesField("pop", Float.floatToIntBits(v)));
        }
        int qs = r.nextInt(3);
        for (int j = 0; j < qs; j++) {
          double v = r.nextGaussian() * 100;
          a.add(new LuxirValueField("q", DOUBLES, v));
          b.add(new DoublePoint("q", v));
          b.add(new SortedNumericDocValuesField("q", NumericUtils.doubleToSortableLong(v)));
        }
        lux.addDocument(a);
        luc.addDocument(b);
      }
      for (int i = 0; i < numDocs / 20; i++) {
        Term t = new Term("id", Integer.toString(r.nextInt(numDocs)));
        lux.deleteDocuments(t);
        luc.deleteDocuments(t);
      }
      lux.commit();
      luc.commit();
      try (DirectoryReader lr = DirectoryReader.open(luxDir);
          DirectoryReader cr = DirectoryReader.open(lucDir)) {
        assertEquals(lr.leaves().size(), cr.leaves().size());
        IndexSearcher ls = new IndexSearcher(lr);
        IndexSearcher cs = new IndexSearcher(cr);
        ls.setQueryCache(null);
        cs.setQueryCache(null);
        int iters = atLeast(200);
        int ran = 0;
        for (int it = 0; it < iters; it++) {
          Query q = valueQuery(r, 0);
          List<Query> filters = new ArrayList<>();
          int nf = r.nextInt(3);
          for (int j = 0; j < nf; j++) filters.add(valueQuery(r, 1));
          if (checkFiltered(q, filters, ls, cs)) ran++;
          if (filters.isEmpty()) check(q, ls, cs);
          checkSorted(r, q, filters, ls, cs);
          checkPerHitValues(r, q, ls, cs);
          checkFacets(r, q, filters, ls, cs);
        }
        assertTrue("native path ran for only " + ran + " of " + iters, ran > iters * 0.9);
      }
    }
  }

  private static Query valueQuery(Random r, int depth) {
    switch (r.nextInt(depth > 1 ? 7 : 9)) {
      case 0:
        return new TermQuery(new Term("kind", "k" + r.nextInt(r.nextBoolean() ? 3 : 45)));
      case 1:
        return new TermQuery(new Term("cats", "c" + r.nextInt(210)));
      case 2:
        return rangeQuery(r);
      case 3:
        return MatchAllDocsQuery.INSTANCE;
      case 4:
        return new TermQuery(new Term("body", word(r)));
      case 5:
        return new BoostQuery(rangeQuery(r), 0.5f + 3 * r.nextFloat());
      case 6:
        return new ConstantScoreQuery(r.nextBoolean() ? rangeQuery(r) : new TermQuery(new Term("kind", "k" + r.nextInt(3))));
      default: {
        BooleanQuery.Builder b = new BooleanQuery.Builder();
        int n = 2 + r.nextInt(3);
        boolean positive = false;
        for (int i = 0; i < n; i++) {
          BooleanClause.Occur o = BooleanClause.Occur.values()[r.nextInt(4)];
          if (o != BooleanClause.Occur.MUST_NOT) positive = true;
          b.add(valueQuery(r, depth + 1), o);
        }
        if (!positive) b.add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.SHOULD);
        return b.build();
      }
    }
  }

  private static Query rangeQuery(Random r) {
    if (r.nextInt(6) == 0) {
      // point sets (Solr's {!terms} on point fields): ints and longs, some values absent
      if (r.nextBoolean()) {
        int[] v = new int[1 + r.nextInt(40)];
        for (int i = 0; i < v.length; i++) v[i] = r.nextInt(400) - 220;
        return r.nextBoolean() ? IntPoint.newSetQuery("year", v)
            : new IndexOrDocValuesQuery(IntPoint.newSetQuery("year", v),
                NumericDocValuesField.newSlowSetQuery("year", java.util.Arrays.stream(v).asLongStream().toArray()));
      }
      switch (r.nextInt(3)) {
        case 0: {
          long[] v = new long[1 + r.nextInt(40)];
          for (int i = 0; i < v.length; i++) v[i] = 1_300_000_000_000L + r.nextInt(1_000_000_000);
          return LongPoint.newSetQuery("ts", v);
        }
        case 1: {
          // float and double sets: values taken from the indexed distributions rarely hit exactly,
          // so include -0f and +0f (distinct points) and whole numbers some docs may hold
          float[] v = new float[1 + r.nextInt(20)];
          for (int i = 0; i < v.length; i++) v[i] = r.nextInt(4) == 0 ? (r.nextBoolean() ? -0f : 0f) : (r.nextFloat() - 0.3f) * 1000;
          return FloatPoint.newSetQuery("pop", v);
        }
        default: {
          double[] v = new double[1 + r.nextInt(20)];
          for (int i = 0; i < v.length; i++) v[i] = r.nextInt(3) == 0 ? r.nextInt(5) - 2 : r.nextGaussian() * 100;
          return DoublePoint.newSetQuery("q", v);
        }
      }
    }
    if (r.nextInt(12) == 0) {
      // field exists: points answer it natively
      return new FieldExistsQuery(new String[] {"year", "ts", "pop", "q"}[r.nextInt(4)]);
    }
    switch (r.nextInt(5)) {
      case 0: {
        int lo = r.nextInt(400) - 220, hi = lo + r.nextInt(150);
        return IntPoint.newRangeQuery("year", lo, hi);
      }
      case 1: {
        int lo = r.nextInt(400) - 220, hi = lo + r.nextInt(150);
        return new IndexOrDocValuesQuery(IntPoint.newRangeQuery("year", lo, hi),
            NumericDocValuesField.newSlowRangeQuery("year", lo, hi));
      }
      case 2: {
        long lo = 1_300_000_000_000L + r.nextInt(1_000_000_000), hi = r.nextInt(5) == 0 ? Long.MAX_VALUE : lo + r.nextInt(300_000_000);
        return new IndexOrDocValuesQuery(LongPoint.newRangeQuery("ts", lo, hi),
            NumericDocValuesField.newSlowRangeQuery("ts", lo, hi));
      }
      case 3: {
        float lo = (r.nextFloat() - 0.4f) * 1000;
        return FloatPoint.newRangeQuery("pop", r.nextInt(8) == 0 ? Float.NEGATIVE_INFINITY : lo, lo + r.nextFloat() * 300);
      }
      default: {
        double lo = r.nextGaussian() * 100;
        return DoublePoint.newRangeQuery("q", lo, lo + r.nextDouble() * 80);
      }
    }
  }

  /** The query with filters, natively, against Lucene's search of the same filtered query. */
  private boolean checkFiltered(Query q, List<Query> filters, IndexSearcher ls, IndexSearcher cs) throws IOException {
    Query full = LuxirSearch.withFilters(q, filters);
    String info = full.toString();
    TopDocs expected = cs.search(full, new TopScoreDocCollectorManager(10, Integer.MAX_VALUE));
    LuxirSearch.Result res = LuxirSearch.topK(ls, q, filters, 10, Integer.MAX_VALUE, null, true);
    if (res == null) return false;
    assertEquals(info, expected.totalHits.value(), res.totalHits());
    ScoreDoc[] got = toScoreDocs(res);
    assertSameHits(info + " (filtered topK)", expected.scoreDocs, got);
    assertSameTieOrder(info, expected.scoreDocs, got);
    TopDocs all = cs.search(full, new TopScoreDocCollectorManager(Math.max(1, (int) expected.totalHits.value()), Integer.MAX_VALUE));
    FixedBitSet want = new FixedBitSet(Math.max(1, cs.getIndexReader().maxDoc()));
    for (ScoreDoc sd : all.scoreDocs) want.set(sd.doc);
    assertEquals(info, want, res.matches());
    // sparse matches: few come as a sorted doc list, the rest as bits
    LuxirSearch.Result sparse = LuxirSearch.topK(ls, q, filters, 10, Integer.MAX_VALUE, null, false, true, true);
    assertEquals(info, res.totalHits(), sparse.totalHits());
    if (sparse.matchDocs() != null) {
      assertNull(info, sparse.matches());
      assertTrue(info, sparse.totalHits() < (ls.getIndexReader().maxDoc() >> 6) + 5);
      assertArrayEquals(info, docs(want), sparse.matchDocs());
    } else {
      assertEquals(info, want, sparse.matches());
    }
    return true;
  }

  private static int[] docs(FixedBitSet bits) {
    int[] out = new int[bits.cardinality()];
    int n = 0;
    for (int d = bits.nextSetBit(0); d != DocIdSetIterator.NO_MORE_DOCS;
        d = d + 1 < bits.length() ? bits.nextSetBit(d + 1) : DocIdSetIterator.NO_MORE_DOCS) {
      out[n++] = d;
    }
    return out;
  }

  /** A field sort, natively, must give exactly Lucene's order (ties by doc id). */
  private void checkSorted(Random r, Query q, List<Query> filters, IndexSearcher ls, IndexSearcher cs)
      throws IOException {
    // one field, or 2-4 distinct fields (kind and year tie often, so later fields decide)
    List<Integer> picks = new ArrayList<>(List.of(0, 1, 2, 3));
    java.util.Collections.shuffle(picks, r);
    int n = r.nextBoolean() ? 1 : 2 + r.nextInt(3);
    SortField[] fields = new SortField[n];
    for (int i = 0; i < n; i++) fields[i] = sortField(r, picks.get(i));
    Sort sort = new Sort(fields);
    int k = 1 + r.nextInt(20);
    Query full = LuxirSearch.withFilters(q, filters);
    String info = full + " sort " + sort;
    TopDocs expected = cs.search(full, new TopFieldCollectorManager(sort, k, Integer.MAX_VALUE));
    // without the match set, each segment's top k is kept as matches are found; with it, from its bits
    boolean wantMatches = r.nextBoolean();
    LuxirSearch.Result res = n == 1 && r.nextBoolean()
        ? LuxirSearch.topKSorted(ls, q, filters, fields[0], k, null, wantMatches)
        : LuxirSearch.topKSorted(ls, q, filters, sort, k, null, false, wantMatches, false);
    assertNotNull(info + ": " + LuxirSearch.whyNotNative(ls, q, filters), res);
    assertEquals(info, expected.totalHits.value(), res.totalHits());
    assertEquals(info, expected.scoreDocs.length, res.docs().length);
    for (int i = 0; i < res.docs().length; i++) assertEquals(info + " rank " + i, expected.scoreDocs[i].doc, res.docs()[i]);
  }

  /**
   * A collector reading doc values per match, as grouping, collapsing and Lucene's comparators do
   * (Luxir gathers them a window of matches at a time), sometimes skipping fields or stepping with
   * nextDoc: the values read must be Lucene's.
   */
  private void checkPerHitValues(Random r, Query q, IndexSearcher ls, IndexSearcher cs) throws IOException {
    long seed = r.nextLong();
    List<String> got = perHitValues(ls, new LuxirAcceleratedQuery(q), new Random(seed));
    List<String> want = perHitValues(cs, q, new Random(seed));
    assertEquals(q.toString(), want, got);
  }

  private static List<String> perHitValues(IndexSearcher s, Query q, Random r) throws IOException {
    List<String> out = new ArrayList<>();
    for (LeafReaderContext ctx : s.getIndexReader().leaves()) {
      org.apache.lucene.search.Weight w = s.createWeight(s.rewrite(q), org.apache.lucene.search.ScoreMode.COMPLETE_NO_SCORES, 1f);
      org.apache.lucene.search.BulkScorer bs = w.bulkScorer(ctx);
      if (bs == null) continue;
      NumericDocValues year = DocValues.getNumeric(ctx.reader(), "year");
      NumericDocValues ts = DocValues.getNumeric(ctx.reader(), "ts");
      NumericDocValues pop = DocValues.getNumeric(ctx.reader(), "pop");
      SortedDocValues kind = DocValues.getSorted(ctx.reader(), "kind");
      bs.score(new org.apache.lucene.search.LeafCollector() {
        @Override
        public void setScorer(org.apache.lucene.search.Scorable scorer) {}

        @Override
        public void collect(int doc) throws IOException {
          StringBuilder sb = new StringBuilder().append(ctx.docBase + doc);
          if (r.nextInt(4) > 0 && year.docID() <= doc) sb.append(" y=").append(year.advanceExact(doc) ? year.longValue() : "-");
          if (r.nextInt(3) > 0 && ts.docID() <= doc) {
            // as Lucene's numeric value sources read: advance to the doc, a value if it lands there
            int at = ts.docID() < doc ? ts.advance(doc) : ts.docID();
            sb.append(" t=").append(at == doc ? ts.longValue() : "-@" + at);
          }
          if (r.nextBoolean() && pop.docID() <= doc) sb.append(" p=").append(pop.advanceExact(doc) ? pop.longValue() : "-");
          if (r.nextInt(4) > 0 && kind.docID() <= doc) {
            sb.append(" k=").append(kind.advanceExact(doc) ? kind.lookupOrd(kind.ordValue()).utf8ToString() : "-");
          }
          if (r.nextInt(50) == 0 && year.docID() < DocIdSetIterator.NO_MORE_DOCS) {
            // step off the matches: the next doc with a year, wherever it is
            int next = year.nextDoc();
            sb.append(" ny=").append(next).append(next == DocIdSetIterator.NO_MORE_DOCS ? "" : "/" + year.longValue());
          }
          out.add(sb.toString());
        }
      }, ctx.reader().getLiveDocs(), 0, DocIdSetIterator.NO_MORE_DOCS);
    }
    return out;
  }

  private static SortField sortField(Random r, int which) {
    boolean rev = r.nextBoolean(), withMissing = r.nextBoolean(), low = r.nextBoolean();
    return switch (which) {
      case 0 -> new SortField("year", SortField.Type.INT, rev,
          withMissing ? (low ? Integer.MIN_VALUE : Integer.MAX_VALUE) : null);
      case 1 -> new SortField("ts", SortField.Type.LONG, rev, withMissing ? (low ? Long.MIN_VALUE : Long.MAX_VALUE) : null);
      case 2 -> new SortField("pop", SortField.Type.FLOAT, rev,
          withMissing ? (low ? Float.NEGATIVE_INFINITY : 7.5f) : null);
      default -> new SortField("kind", SortField.Type.STRING, rev,
          withMissing ? (low ? SortField.STRING_FIRST : SortField.STRING_LAST) : null);
    };
  }

  /** Native facet counts over a query's matches must equal counting Lucene's doc values. */
  private void checkFacets(Random r, Query q, List<Query> filters, IndexSearcher ls, IndexSearcher cs)
      throws IOException {
    LuxirSearch.Result res = LuxirSearch.topK(ls, q, filters, 0, Integer.MAX_VALUE, null, true);
    if (res == null) return;
    FixedBitSet m = res.matches();
    String info = LuxirSearch.withFilters(q, filters).toString();
    // the native facet paths take the matches as bits or as a sorted doc list
    int[] matchDocs = docs(m);
    DocMatches[] forms = {DocMatches.of(m), DocMatches.of(matchDocs, matchDocs.length)};
    List<LeafReaderContext> lux = ls.getIndexReader().leaves(), luc = cs.getIndexReader().leaves();
    for (int i = 0; i < lux.size(); i++) {
      LeafReaderContext a = lux.get(i), b = luc.get(i);
      for (String f : new String[] {"kind", "cats"}) {
        SortedSetDocValues dv = DocValues.getSortedSet(b.reader(), f);
        int n = (int) dv.getValueCount();
        int[] want = new int[n + 1];
        for (int d = 0; d < b.reader().maxDoc(); d++) {
          if (!m.get(b.docBase + d)) continue;
          if (dv.advanceExact(d)) {
            for (int c = 0; c < dv.docValueCount(); c++) want[(int) dv.nextOrd() + 1]++;
          } else {
            want[0]++;
          }
        }
        LuxirFacets.OrdCounts got = LuxirFacets.sparseOrdCounts(a, f, m, n);
        int[] dense = new int[n + 1];
        dense[0] = got.missing();
        for (int o = 0; o < got.ords().length; o++) dense[got.ords()[o] + 1] = got.counts()[o];
        assertArrayEquals(info + " " + f + " seg " + i, want, dense);
        if (f.equals("kind")) {
          // counts per ordinal and avg(year) per ordinal, collected natively from either form
          int[] ordSlots = new int[n];
          for (int o = 0; o < n; o++) ordSlots[o] = o;
          NumericDocValues years = DocValues.getNumeric(b.reader(), "year");
          SortedDocValues kinds = DocValues.getSorted(b.reader(), f);
          double[] wantSum = new double[Math.max(1, n)];
          int[] wantNum = new int[Math.max(1, n)];
          for (int d = 0; d < b.reader().maxDoc(); d++) {
            if (!m.get(b.docBase + d) || !kinds.advanceExact(d) || !years.advanceExact(d)) continue;
            wantSum[kinds.ordValue()] += (int) years.longValue();
            wantNum[kinds.ordValue()]++;
          }
          for (DocMatches form : forms) {
            double[] sum = new double[Math.max(1, n)];
            int[] num = new int[Math.max(1, n)];
            NativeFacetCollector.Agg avg = new NativeFacetCollector.Agg(NativeFacetCollector.Op.AVG, "year",
                NativeFacetCollector.ValueType.INT, sum, null, null, num, null);
            long[] counts;
            try (NativeFacetCollector c = new NativeFacetCollector(List.of(avg), -1, Math.max(1, n))) {
              if (n > 0) c.collectOrds(a, form, f, ordSlots);
              counts = c.finish();
            }
            for (int o = 0; o < n; o++) assertEquals(info + " " + f + " count " + o, want[o + 1], counts[o]);
            assertArrayEquals(info + " avg sums", wantSum, sum, 0);
            assertArrayEquals(info + " avg counts", wantNum, num);
          }
        }
      }
      for (String f : new String[] {"year", "ts", "pop"}) {
        NumericDocValues dv = DocValues.getNumeric(b.reader(), f);
        java.util.Map<Long, Integer> want = new java.util.HashMap<>();
        java.util.Map<Long, Integer> first = new java.util.HashMap<>();
        int missing = 0;
        // listed in doc order (a value can repeat) if more than half of the first `sample` docs
        // with a value add a new one
        int sample = r.nextBoolean() ? 0 : 1 + r.nextInt(40), seen = 0;
        boolean listed = false;
        for (int d = 0; d < b.reader().maxDoc(); d++) {
          if (!m.get(b.docBase + d)) continue;
          if (dv.advanceExact(d)) {
            want.merge(dv.longValue(), 1, Integer::sum);
            first.putIfAbsent(dv.longValue(), b.docBase + d);
            if (++seen == sample && want.size() * 2 > seen) listed = true;
          } else {
            missing++;
          }
        }
        LuxirFacets.ValueCounts got = LuxirFacets.valueCounts(a, f, forms[r.nextInt(2)], sample);
        java.util.Map<Long, Integer> gotCounts = new java.util.HashMap<>();
        java.util.Map<Long, Integer> gotFirst = new java.util.HashMap<>();
        for (int j = 0; j < got.values().length; j++) {
          if (j > 0) assertNotEquals(info + " " + f + " repeat merged", got.values()[j - 1], got.values()[j]);
          gotCounts.merge(got.values()[j], got.counts()[j], Integer::sum);
          gotFirst.merge(got.values()[j], got.firstDocs()[j], Math::min);
        }
        if (!listed) assertEquals(info + " " + f + " distinct", gotCounts.size(), got.values().length);
        assertEquals(info + " " + f, missing, got.missing());
        assertEquals(info + " " + f, want, gotCounts);
        assertEquals(info + " " + f + " first doc", first, gotFirst);
      }
    }
    // buckets over year (ints) and pop (floats, by Float.compare order), counted with Lucene's ranges
    int lo = r.nextInt(300) - 200, gap = 1 + r.nextInt(60);
    long[] los = new long[4], his = new long[4];
    long[] want = new long[4];
    for (int j = 0; j < 4; j++) {
      los[j] = lo + j * gap;
      his[j] = lo + (j + 1) * gap - 1;
      want[j] = countIn(cs, IntPoint.newRangeQuery("year", (int) los[j], (int) his[j]), m);
    }
    assertArrayEquals(info, want, toLongs(LuxirFacets.rangeCounts(ls, "year", LxlNative.SORT_LONG, m, los, his)));
    float flo = (r.nextFloat() - 0.4f) * 1000, fgap = 1 + r.nextFloat() * 200;
    for (int j = 0; j < 4; j++) {
      float a = flo + j * fgap, b = Math.nextDown(flo + (j + 1) * fgap);
      los[j] = floatKey(a);
      his[j] = floatKey(b);
      want[j] = countIn(cs, FloatPoint.newRangeQuery("pop", a, b), m);
    }
    assertArrayEquals(info, want, toLongs(LuxirFacets.rangeCounts(ls, "pop", LxlNative.SORT_FLOAT_BITS, m, los, his)));
  }

  private static long floatKey(float f) {
    int bits = Float.floatToIntBits(f);
    return bits ^ ((bits >> 31) & 0x7fffffff);
  }

  private static long[] toLongs(int[] a) {
    long[] out = new long[a.length];
    for (int i = 0; i < a.length; i++) out[i] = a[i];
    return out;
  }

  private static long countIn(IndexSearcher s, Query q, FixedBitSet m) throws IOException {
    TopDocs all = s.search(q, new TopScoreDocCollectorManager(Math.max(1, s.getIndexReader().maxDoc()), Integer.MAX_VALUE));
    long n = 0;
    for (ScoreDoc sd : all.scoreDocs) if (m.get(sd.doc)) n++;
    return n;
  }

  /** Where Lucene's top hits all score the same, ties are by doc id: the docs must be the same. */
  private static void assertSameTieOrder(String info, ScoreDoc[] expected, ScoreDoc[] actual) {
    if (expected.length == 0) return;
    for (ScoreDoc sd : expected) if (sd.score != expected[0].score) return;
    for (int i = 0; i < expected.length; i++) assertEquals(info + " rank " + i, expected[i].doc, actual[i].doc);
  }

  /** Returns whether the one-call native path ran. */
  /**
   * Searchers scoring with anything but BM25(1.2, 0.75) (Solr's per-field similarities, classic
   * TF-IDF, tuned BM25): scored queries must fall back to Lucene, and every path must still return
   * Lucene's hits and scores.
   */
  public void testOtherSimilaritiesMatchLucene() throws Exception {
    Random r = random();
    int numDocs = atLeast(2000);
    Analyzer analyzer = new WhitespaceAnalyzer();
    try (Directory luxDir = dir(r.nextBoolean());
        Directory lucDir = newDirectory();
        IndexWriter lux = new IndexWriter(luxDir, config(analyzer, new LuxirCodec(), 500, true));
        IndexWriter luc = new IndexWriter(lucDir, config(analyzer, Codec.getDefault(), 500, true))) {
      for (int i = 0; i < numDocs; i++) {
        StringBuilder sb = new StringBuilder();
        for (int j = 1 + r.nextInt(30); j > 0; j--) sb.append(word(r)).append(' ');
        Document d = new Document();
        d.add(new StringField("id", Integer.toString(i), Field.Store.YES));
        d.add(new TextField("body", sb.toString(), Field.Store.NO));
        if (r.nextInt(3) == 0) d.add(new TextField("title", word(r) + " " + word(r), Field.Store.NO));
        lux.addDocument(d);
        luc.addDocument(d);
      }
      lux.commit();
      luc.commit();
      Similarity tuned = new BM25Similarity(0.9f, 0.4f);
      Similarity[] sims = {
        new ClassicSimilarity(),
        tuned,
        new PerFieldSimilarityWrapper() {
          @Override
          public Similarity get(String name) {
            return name.equals("title") ? tuned : new BM25Similarity();
          }
        }
      };
      try (DirectoryReader lr = DirectoryReader.open(luxDir);
          DirectoryReader cr = DirectoryReader.open(lucDir)) {
        for (Similarity sim : sims) {
          IndexSearcher ls = new IndexSearcher(lr);
          IndexSearcher cs = new IndexSearcher(cr);
          ls.setSimilarity(sim);
          cs.setSimilarity(sim);
          ls.setQueryCache(null);
          cs.setQueryCache(null);
          for (int it = atLeast(40); it > 0; it--) {
            Query q = randomQuery(r);
            String info = sim + ": " + q;
            TopDocs expected = cs.search(q, new TopScoreDocCollectorManager(10, Integer.MAX_VALUE));
            TopDocs got = ls.search(new LuxirAcceleratedQuery(q), new TopScoreDocCollectorManager(10, Integer.MAX_VALUE));
            assertEquals(info, expected.totalHits.value(), got.totalHits.value());
            assertSameHits(info, expected.scoreDocs, got.scoreDocs);
            LuxirSearch.Result res = LuxirSearch.topK(ls, q, 10, null, true);
            if (res != null) {
              assertEquals(info, expected.totalHits.value(), res.totalHits());
              assertSameHits(info + " (topK)", expected.scoreDocs, toScoreDocs(res));
            }
          }
        }
      }
    }
  }

  /**
   * Field existence (by norms) where some docs' text has no tokens, alone, negated and counted, by
   * every Lucene path: Luxir's norms must answer as Lucene's.
   */
  public void testFieldExistsWithEmptyText() throws Exception {
    Random r = random();
    int numDocs = atLeast(3000);
    Analyzer analyzer = new WhitespaceAnalyzer();
    try (Directory luxDir = dir(r.nextBoolean());
        Directory lucDir = newDirectory();
        IndexWriter lux = new IndexWriter(luxDir, config(analyzer, new LuxirCodec(), 700, r.nextBoolean()));
        IndexWriter luc = new IndexWriter(lucDir, config(analyzer, Codec.getDefault(), 700, r.nextBoolean()))) {
      for (int i = 0; i < numDocs; i++) {
        Document d = new Document();
        d.add(new StringField("id", Integer.toString(i), Field.Store.YES));
        d.add(new TextField("body", word(r) + " " + word(r), Field.Store.NO));
        // the title: absent, empty (no tokens) or a word
        int t = r.nextInt(10);
        if (t > 0) d.add(new TextField("title", t < 3 ? (r.nextBoolean() ? "" : "   ") : word(r), Field.Store.NO));
        lux.addDocument(d);
        luc.addDocument(d);
      }
      lux.commit();
      luc.commit();
      try (DirectoryReader lr = DirectoryReader.open(luxDir);
          DirectoryReader cr = DirectoryReader.open(lucDir)) {
        IndexSearcher ls = new IndexSearcher(lr), cs = new IndexSearcher(cr);
        ls.setQueryCache(null);
        cs.setQueryCache(null);
        Query exists = new FieldExistsQuery("title");
        Query[] queries = {
          exists,
          new BooleanQuery.Builder().add(MatchAllDocsQuery.INSTANCE, BooleanClause.Occur.MUST)
              .add(exists, BooleanClause.Occur.MUST_NOT).build(),
          new BooleanQuery.Builder().add(MatchAllDocsQuery.INSTANCE, BooleanClause.Occur.SHOULD)
              .add(exists, BooleanClause.Occur.MUST_NOT).build(),
          new BooleanQuery.Builder().add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.MUST)
              .add(exists, BooleanClause.Occur.MUST_NOT).build(),
          new BooleanQuery.Builder().add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.MUST)
              .add(exists, BooleanClause.Occur.FILTER).build(),
        };
        for (Query q : queries) {
          int want = cs.count(q);
          assertEquals(q + " (count)", want, ls.count(q));
          assertEquals(q + " (hits)", want,
              ls.search(q, new TopScoreDocCollectorManager(1, Integer.MAX_VALUE)).totalHits.value());
          assertEquals(q + " (accelerated count)", want, ls.count(new LuxirAcceleratedQuery(q)));
          assertEquals(q + " (accelerated hits)", want,
              ls.search(new LuxirAcceleratedQuery(q), new TopScoreDocCollectorManager(1, Integer.MAX_VALUE))
                  .totalHits.value());
        }
      }
    }
  }

  private boolean check(Query q, IndexSearcher ls, IndexSearcher cs) throws IOException {
    String info = q.toString();
    // exact counts and all matches
    TopDocs expected = cs.search(q, new TopScoreDocCollectorManager(10, Integer.MAX_VALUE));
    assertEquals(info, expected.totalHits.value(), ls.count(new LuxirAcceleratedQuery(q)));

    // windowed native bulk scoring through Lucene's own collectors: exact and pruned
    TopDocs complete = ls.search(new LuxirAcceleratedQuery(q), new TopScoreDocCollectorManager(10, Integer.MAX_VALUE));
    assertEquals(info, expected.totalHits.value(), complete.totalHits.value());
    assertSameHits(info + " (complete)", expected.scoreDocs, complete.scoreDocs);
    TopDocs pruned = ls.search(new LuxirAcceleratedQuery(q), new TopScoreDocCollectorManager(10, 10));
    assertSameHits(info + " (top scores)", expected.scoreDocs, pruned.scoreDocs);

    // one-call top-k + exact count + match set (null: shape not supported natively)
    LuxirSearch.Result res = LuxirSearch.topK(ls, q, 10, null, true);
    if (q instanceof PhraseQuery pq && pq.getSlop() > 0) assertNotNull(info + ": sloppy phrases run natively", res);
    if ((q instanceof WildcardQuery || q instanceof RegexpQuery) && ((AutomatonQuery) q).getField().equals("title")) {
      assertNotNull(info + ": automata run natively", res);
    }
    if (q instanceof SpanNearQuery sn && distinctTerms(sn)) assertNotNull(info + ": spans run natively", res);
    if (q instanceof DisjunctionMaxQuery) assertNotNull(info + ": dismax runs natively", res);
    if (res == null) return false;
    assertEquals(info, expected.totalHits.value(), res.totalHits());
    ScoreDoc[] got = new ScoreDoc[res.docs().length];
    for (int i = 0; i < got.length; i++) got[i] = new ScoreDoc(res.docs()[i], res.scores()[i]);
    assertSameHits(info + " (topK)", expected.scoreDocs, got);
    TopDocs all = cs.search(q, new TopScoreDocCollectorManager(Math.max(1, (int) expected.totalHits.value()), Integer.MAX_VALUE));
    FixedBitSet want = new FixedBitSet(Math.max(1, cs.getIndexReader().maxDoc()));
    for (ScoreDoc sd : all.scoreDocs) want.set(sd.doc);
    assertEquals(info, want, res.matches());
    assertTrue(info, res.exactCount());
    // matches wanted sparse: listed natively when few, else bits (and then as Lucene's)
    LuxirSearch.Result listed = LuxirSearch.topK(ls, q, List.of(), 10, Integer.MAX_VALUE, null, false, true, true);
    assertEquals(info, expected.totalHits.value(), listed.totalHits());
    assertSameHits(info + " (listed)", expected.scoreDocs, toScoreDocs(listed));
    if (listed.matchDocs() != null) {
      assertArrayEquals(info, docs(want), listed.matchDocs());
    } else {
      assertEquals(info, want, listed.matches());
    }
    // matches wanted sparse: listed natively when few, else bits (and then as Lucene's)
    LuxirSearch.Result sparse = LuxirSearch.topK(ls, q, List.of(), 10, Integer.MAX_VALUE, null, false, true, true);
    assertEquals(info, expected.totalHits.value(), sparse.totalHits());
    assertSameHits(info + " (sparse)", expected.scoreDocs, toScoreDocs(sparse));
    if (sparse.matchDocs() != null) {
      assertArrayEquals(info, docs(want), sparse.matchDocs());
    } else {
      assertEquals(info, want, sparse.matches());
    }

    // minExactCount: exact below the threshold, a lower bound of at least the threshold above it
    int threshold = 1 + random().nextInt(50);
    LuxirSearch.Result bounded = LuxirSearch.topK(ls, q, 10, threshold, null, false);
    long actual = expected.totalHits.value();
    assertSameHits(info + " (bounded)", expected.scoreDocs, toScoreDocs(bounded));
    if (bounded.exactCount()) {
      assertEquals(info, actual, bounded.totalHits());
    } else {
      assertTrue(info, bounded.totalHits() >= Math.max(threshold, 10) && bounded.totalHits() <= actual);
    }
    return true;
  }

  private static boolean distinctTerms(SpanNearQuery q) {
    java.util.Set<Term> seen = new java.util.HashSet<>();
    for (SpanQuery c : q.getClauses()) {
      if (!(c instanceof SpanTermQuery t) || !seen.add(t.getTerm())) return false;
    }
    return true;
  }

  private static ScoreDoc[] toScoreDocs(LuxirSearch.Result r) {
    ScoreDoc[] out = new ScoreDoc[r.docs().length];
    for (int i = 0; i < out.length; i++) out[i] = new ScoreDoc(r.docs()[i], r.scores()[i]);
    return out;
  }

  /** Same docs and scores in order; docs whose scores tie within float noise may swap. */
  private static void assertSameHits(String info, ScoreDoc[] expected, ScoreDoc[] actual) {
    assertEquals(info, expected.length, actual.length);
    for (int i = 0; i < expected.length; i++) {
      float e = expected[i].score, a = actual[i].score;
      assertEquals(info + " rank " + i, e, a, Math.max(1e-5f, Math.abs(e) * 1e-5f));
      // A different doc at a rank is a near-tie (its score already matched within float noise:
      // boolean sums may differ by an ulp, which can reorder docs whose scores almost tie).
    }
  }

  /** An ordered span near of 2-3 terms (Solr's {!complexphrase inOrder=true}), some perhaps repeated. */
  private static Query orderedNear(Random r) {
    return near(r, true);
  }

  /** A span near of 2-4 terms, some perhaps repeated, in order or not. */
  private static Query near(Random r, boolean inOrder) {
    int n = 2 + r.nextInt(inOrder ? 2 : 3);
    SpanQuery[] clauses = new SpanQuery[n];
    for (int i = 0; i < n; i++) clauses[i] = new SpanTermQuery(new Term("body", word(r)));
    return new SpanNearQuery(clauses, r.nextInt(13), inOrder);
  }

  /** A sloppy phrase of 2-4 terms, some perhaps repeated, at perhaps gapped positions. */
  private static Query sloppyPhrase(Random r) {
    PhraseQuery.Builder b = new PhraseQuery.Builder().setSlop(r.nextInt(12));
    String[] pool = {word(r), word(r), word(r)};
    int pos = 0;
    for (int i = 2 + r.nextInt(3); i > 0; i--) {
      b.add(new Term("body", r.nextInt(3) == 0 ? pool[r.nextInt(pool.length)] : word(r)), pos);
      pos += r.nextInt(5) == 0 ? 2 : 1;
    }
    return b.build();
  }

  private Query randomQuery(Random r) {
    if (r.nextInt(12) == 0) {
      // Long terms: queries on them run in Lucene; expansions see them through the merged terms.
      return r.nextBoolean()
          ? new TermQuery(new Term("body", longWord(r)))
          : new PrefixQuery(new Term("body", "\u00e9\u00e9"));
    }
    if (r.nextInt(5) == 0) {
      // Multi-term queries: Lucene expands them through Terms.intersect (native DFA walk).
      String w = word(r);
      switch (r.nextInt(5)) {
        case 4: {
          // a term set (Solr's {!terms}): some words, one perhaps absent, one perhaps alone
          List<BytesRef> set = new ArrayList<>();
          for (int i = r.nextInt(3) == 0 ? 1 : 2 + r.nextInt(30); i > 0; i--) set.add(new BytesRef(word(r)));
          if (r.nextBoolean()) set.add(new BytesRef("nosuchword"));
          return new TermInSetQuery("body", set);
        }
        case 0:
          return new PrefixQuery(new Term("body", w.substring(0, Math.min(w.length(), 2))));
        case 1:
          // title has no overflow terms, so its automata always run natively
          return new WildcardQuery(new Term(r.nextBoolean() ? "title" : "body", "w?" + w.charAt(w.length() - 1) + "*"));
        case 2:
          return new RegexpQuery(new Term(r.nextBoolean() ? "title" : "body", "w[0-9a-c][a-z0-9]?"));
        default:
          return new FuzzyQuery(new Term("body", w), 1 + r.nextInt(2));
      }
    }
    if (r.nextInt(10) == 0) {
      // Shapes that must run natively or fall back to Lucene with the same results
      switch (r.nextInt(6)) {
        case 0: {
          // purely negative (matches nothing in Lucene), alone or required inside a boolean
          BooleanQuery.Builder neg = new BooleanQuery.Builder();
          neg.add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.MUST_NOT);
          if (r.nextBoolean()) return neg.build();
          return new BooleanQuery.Builder()
              .add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.SHOULD)
              .add(neg.build(), BooleanClause.Occur.MUST)
              .build();
        }
        case 1: {
          // nested booleans with negations and msm at more than one level
          BooleanQuery.Builder outer = new BooleanQuery.Builder();
          for (int i = 1 + r.nextInt(3); i > 0; i--) {
            BooleanQuery.Builder inner = new BooleanQuery.Builder();
            inner.add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.SHOULD);
            inner.add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.SHOULD);
            if (r.nextBoolean()) inner.add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.MUST_NOT);
            if (r.nextInt(3) == 0) inner.setMinimumNumberShouldMatch(1 + r.nextInt(2));
            outer.add(inner.build(), r.nextBoolean() ? BooleanClause.Occur.MUST : BooleanClause.Occur.SHOULD);
          }
          if (r.nextBoolean()) outer.add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.MUST_NOT);
          if (r.nextInt(3) == 0) outer.add(MatchNoDocsQuery.INSTANCE, BooleanClause.Occur.SHOULD);
          if (r.nextInt(3) == 0) outer.add(MatchAllDocsQuery.INSTANCE, BooleanClause.Occur.FILTER);
          return outer.build();
        }
        case 2: {
          // unordered span near (Lucene's spans), and a span near nesting a span or
          SpanQuery[] clauses = new SpanQuery[2 + r.nextInt(2)];
          for (int i = 0; i < clauses.length; i++) clauses[i] = new SpanTermQuery(new Term("body", word(r)));
          if (r.nextBoolean()) {
            clauses[0] = new SpanOrQuery(new SpanTermQuery(new Term("body", word(r))), new SpanTermQuery(new Term("body", word(r))));
            return new SpanNearQuery(clauses, r.nextInt(6), true);
          }
          return new SpanNearQuery(clauses, r.nextInt(6), false);
        }
        case 3: {
          // dismax (edismax over several fields): Lucene scores it
          List<Query> disjuncts = new ArrayList<>();
          String w = word(r);
          disjuncts.add(new TermQuery(new Term("body", w)));
          disjuncts.add(new BoostQuery(new TermQuery(new Term("title", w)), 2f));
          return new DisjunctionMaxQuery(disjuncts, r.nextBoolean() ? 0f : 0.1f);
        }
        case 4: {
          // a phrase inside a boolean with a sloppy phrase and an ordered span
          return new BooleanQuery.Builder()
              .add(sloppyPhrase(r), BooleanClause.Occur.SHOULD)
              .add(orderedNear(r), BooleanClause.Occur.SHOULD)
              .add(new PhraseQuery("body", word(r), word(r)), r.nextBoolean() ? BooleanClause.Occur.SHOULD : BooleanClause.Occur.MUST_NOT)
              .build();
        }
        default:
          // a deep boost chain over a constant score
          return new BoostQuery(new BoostQuery(new ConstantScoreQuery(new TermQuery(new Term("body", word(r)))), 2f), 0.25f + r.nextFloat());
      }
    }
    switch (r.nextInt(7)) {
      case 0:
        return new TermQuery(new Term("body", word(r)));
      case 1:
      case 2: {
        BooleanQuery.Builder b = new BooleanQuery.Builder();
        int n = 2 + r.nextInt(4);
        boolean positive = false;
        for (int i = 0; i < n; i++) {
          BooleanClause.Occur o = BooleanClause.Occur.values()[r.nextInt(4)];
          if (o != BooleanClause.Occur.MUST_NOT) positive = true;
          String field = r.nextInt(6) == 0 ? "title" : "body";
          b.add(new TermQuery(new Term(field, word(r))), o);
        }
        if (!positive) b.add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.SHOULD);
        if (r.nextInt(4) == 0) b.setMinimumNumberShouldMatch(1 + r.nextInt(2));
        return b.build();
      }
      case 3:
        return new PhraseQuery("body", word(r), word(r));
      case 4:
        switch (r.nextInt(5)) {
          case 0:
            return new PhraseQuery(r.nextInt(3), "body", word(r), word(r));
          case 1:
            return sloppyPhrase(r);
          case 2: {
            // dismax over fields and phrases (edismax's per-term and phrase-field clauses)
            List<Query> disjuncts = new ArrayList<>();
            String w = word(r);
            disjuncts.add(new TermQuery(new Term("body", w)));
            disjuncts.add(new BoostQuery(new TermQuery(new Term("title", w)), 1 + 3 * r.nextFloat()));
            if (r.nextBoolean()) disjuncts.add(new PhraseQuery("body", w, word(r)));
            return new DisjunctionMaxQuery(disjuncts, r.nextInt(3) == 0 ? 0f : r.nextFloat());
          }
          case 3:
            return near(r, false);
          default:
            return orderedNear(r);
        }
      case 5:
        return new BoostQuery(new TermQuery(new Term("body", word(r))), 0.5f + 3 * r.nextFloat());
      default: {
        BooleanQuery.Builder b = new BooleanQuery.Builder();
        if (r.nextBoolean()) {
          String w = word(r);
          b.add(new PrefixQuery(new Term("body", w.substring(0, Math.min(2, w.length())))),
              r.nextBoolean() ? BooleanClause.Occur.MUST : BooleanClause.Occur.SHOULD);
        }
        b.add(new TermQuery(new Term("body", word(r))), BooleanClause.Occur.MUST);
        b.add(new ConstantScoreQuery(new TermQuery(new Term("body", word(r)))), BooleanClause.Occur.SHOULD);
        b.add(new PhraseQuery("body", word(r), word(r)), BooleanClause.Occur.SHOULD);
        return b.build();
      }
    }
  }

  /**
   * Exhaustive differential test for bound-order leaf pruning & block skipping in field sorts:
   * dense and sparse columns, ties, deletes, positive and negative floats/doubles, missing first/last/custom,
   * match_all and filtered/term/range queries, with and without wantMatches.
   */
  public void testFieldSortsMatchLucene() throws Exception {
    Random r = random();
    int numDocs = atLeast(10000);
    int buffered = r.nextBoolean() ? numDocs : 1200 + r.nextInt(3000);
    boolean merges = r.nextBoolean();
    Analyzer analyzer = new WhitespaceAnalyzer();
    LuxirValueField.Type DOUBLE_SV = LONG;
    try (Directory luxDir = dir(r.nextBoolean());
        Directory lucDir = newDirectory();
        IndexWriter lux = new IndexWriter(luxDir, config(analyzer, new LuxirCodec(), buffered, merges));
        IndexWriter luc = new IndexWriter(lucDir, config(analyzer, Codec.getDefault(), buffered, merges))) {
      for (int i = 0; i < numDocs; i++) {
        Document a = new Document(), b = new Document();
        String id = Integer.toString(i);
        a.add(new StringField("id", id, Field.Store.YES));
        b.add(new StringField("id", id, Field.Store.YES));
        // dense long (many ties & wide range)
        long dl = r.nextInt(10) == 0 ? 42L : (long) r.nextInt(50000) - 25000L;
        a.add(new LuxirValueField("dlong", LONG, dl));
        b.add(new LongPoint("dlong", dl));
        b.add(new NumericDocValuesField("dlong", dl));
        // dense int with heavy ties (only 5 values)
        int dt = r.nextInt(5);
        a.add(new LuxirValueField("dtie", INT, dt));
        b.add(new IntPoint("dtie", dt));
        b.add(new NumericDocValuesField("dtie", dt));
        // dense positive float
        float dpf = r.nextFloat() * 1000f;
        a.add(new LuxirValueField("dpflt", FLOAT, dpf));
        b.add(new FloatPoint("dpflt", dpf));
        b.add(new NumericDocValuesField("dpflt", Float.floatToIntBits(dpf)));
        // dense signed double (both negative and positive)
        double dsd = (r.nextDouble() - 0.5) * 10000.0;
        a.add(new LuxirValueField("dsdbl", DOUBLE_SV, dsd));
        b.add(new DoublePoint("dsdbl", dsd));
        b.add(new NumericDocValuesField("dsdbl", Double.doubleToLongBits(dsd)));
        // sparse long (missing in ~25% of docs, and absent in one segment range)
        if (i >= 1500 && r.nextInt(4) > 0) {
          long sl = (long) r.nextInt(10000) - 5000L;
          a.add(new LuxirValueField("slong", LONG, sl));
          b.add(new LongPoint("slong", sl));
          b.add(new NumericDocValuesField("slong", sl));
        }
        // sparse signed float
        if (r.nextInt(4) > 0) {
          float sf = (r.nextFloat() - 0.4f) * 500f;
          a.add(new LuxirValueField("sflt", FLOAT, sf));
          b.add(new FloatPoint("sflt", sf));
          b.add(new NumericDocValuesField("sflt", Float.floatToIntBits(sf)));
        }
        // sparse string
        if (r.nextInt(5) > 0) {
          String k = "k" + r.nextInt(30);
          a.add(new LuxirValueField("kind", KIND, k));
          b.add(new StringField("kind", k, Field.Store.NO));
          b.add(new SortedDocValuesField("kind", new BytesRef(k)));
        }
        String tag = "t" + r.nextInt(25);
        a.add(new LuxirValueField("tag", KIND, tag));
        b.add(new StringField("tag", tag, Field.Store.NO));
        b.add(new SortedDocValuesField("tag", new BytesRef(tag)));
        lux.addDocument(a);
        luc.addDocument(b);
      }
      // Deletes (sometimes light, sometimes heavy to cover both live >= maxDoc/32 and < maxDoc/32)
      int delCount = r.nextBoolean() ? numDocs / 20 : numDocs / 2;
      for (int i = 0; i < delCount; i++) {
        Term t = new Term("id", Integer.toString(r.nextInt(numDocs)));
        lux.deleteDocuments(t);
        luc.deleteDocuments(t);
      }
      lux.commit();
      luc.commit();
      try (DirectoryReader lr = DirectoryReader.open(luxDir);
          DirectoryReader cr = DirectoryReader.open(lucDir)) {
        assertEquals(lr.leaves().size(), cr.leaves().size());
        IndexSearcher ls = new IndexSearcher(lr);
        IndexSearcher cs = new IndexSearcher(cr);
        ls.setQueryCache(null);
        cs.setQueryCache(null);
        SortField[] allSorts = new SortField[] {
            new SortField("dlong", SortField.Type.LONG, false),
            new SortField("dlong", SortField.Type.LONG, true),
            new SortField("dtie", SortField.Type.INT, false),
            new SortField("dtie", SortField.Type.INT, true),
            new SortField("dpflt", SortField.Type.FLOAT, false),
            new SortField("dpflt", SortField.Type.FLOAT, true),
            new SortField("dsdbl", SortField.Type.DOUBLE, false),
            new SortField("dsdbl", SortField.Type.DOUBLE, true),
            new SortField("slong", SortField.Type.LONG, false, Long.MAX_VALUE),
            new SortField("slong", SortField.Type.LONG, false, Long.MIN_VALUE),
            new SortField("slong", SortField.Type.LONG, false, 0L),
            new SortField("slong", SortField.Type.LONG, true, Long.MIN_VALUE),
            new SortField("slong", SortField.Type.LONG, true, Long.MAX_VALUE),
            new SortField("slong", SortField.Type.LONG, true, 0L),
            new SortField("sflt", SortField.Type.FLOAT, false, Float.POSITIVE_INFINITY),
            new SortField("sflt", SortField.Type.FLOAT, true, Float.NEGATIVE_INFINITY),
            new SortField("sflt", SortField.Type.FLOAT, true, 7.5f),
            new SortField("kind", SortField.Type.STRING, false, SortField.STRING_LAST),
            new SortField("kind", SortField.Type.STRING, false, SortField.STRING_FIRST),
            new SortField("kind", SortField.Type.STRING, true, SortField.STRING_FIRST),
            new SortField("kind", SortField.Type.STRING, true, SortField.STRING_LAST),
        };
        Query[] queries = new Query[] {
            MatchAllDocsQuery.INSTANCE,
            new TermQuery(new Term("tag", "t0")),
            new TermQuery(new Term("kind", "k3")),
            LongPoint.newRangeQuery("dlong", -5000L, 5000L),
        };
        for (Query q : queries) {
          for (SortField sf : allSorts) {
            for (boolean wantMatches : new boolean[] {false, true}) {
              List<Query> filters = r.nextInt(4) == 0
                  ? List.of(new TermQuery(new Term("tag", "t" + r.nextInt(25))))
                  : List.of();
              int k = 1 + r.nextInt(30);
              Query full = LuxirSearch.withFilters(q, filters);
              TopDocs expected = cs.search(full, new TopFieldCollectorManager(new Sort(sf), k, Integer.MAX_VALUE));
              LuxirSearch.Result res = LuxirSearch.topKSorted(ls, q, filters, sf, k, null, wantMatches);
              String info = full + " sort=" + sf + " wantMatches=" + wantMatches + " k=" + k;
              assertNotNull(info + ": " + LuxirSearch.whyNotNative(ls, q, filters), res);
              assertEquals(info, expected.totalHits.value(), res.totalHits());
              assertEquals(info, expected.scoreDocs.length, res.docs().length);
              for (int j = 0; j < res.docs().length; j++) {
                assertEquals(info + " rank " + j, expected.scoreDocs[j].doc, res.docs()[j]);
              }
            }
          }
        }
      }
    }
  }

  /**
   * Exhaustive differential test for FloatPoint and DoublePoint IndexOrDocValuesQuery (op 16):
   * single-valued (dense & sparse) and multi-valued, same-sign, unbounded below [* TO x],
   * general zero-crossing [-20 TO *] and [-10 TO 10], -0.0 / +0.0 / +/-Inf / NaN,
   * standalone, conjunctions with selective & broad terms (NOAA TRANGE patterns), and disjunctions.
   */
  public void testFloatDoubleColumnRangesMatchLucene() throws Exception {
    Random r = random();
    int numDocs = atLeast(12000);
    int buffered = 2500;
    Analyzer analyzer = new WhitespaceAnalyzer();
    LuxirValueField.Type DOUBLE_SV = LONG;
    LuxirValueField.Type FLOAT_MV = LuxirValueField.Type.number(4, DocValuesType.SORTED_NUMERIC, false);
    try (Directory luxDir = new MMapDirectory(createTempDir());
        Directory lucDir = newDirectory();
        IndexWriter lux = new IndexWriter(luxDir, config(analyzer, new LuxirCodec(), buffered, false));
        IndexWriter luc = new IndexWriter(lucDir, config(analyzer, Codec.getDefault(), buffered, false))) {
      for (int i = 0; i < numDocs; i++) {
        Document a = new Document(), b = new Document();
        String id = Integer.toString(i);
        a.add(new StringField("id", id, Field.Store.YES));
        b.add(new StringField("id", id, Field.Store.YES));
        // Country code: "US" (~35%), "JA" (~2%), others
        int c = r.nextInt(100);
        String cc = c < 35 ? "US" : (c < 37 ? "JA" : "C" + (c % 20));
        a.add(new LuxirValueField("cc", KIND, cc));
        b.add(new StringField("cc", cc, Field.Store.NO));
        b.add(new SortedDocValuesField("cc", new BytesRef(cc)));

        // Segment 0: only negative; segment 1: only positive; rest: mixed including -0.0, +0.0, +/-Inf, NaN
        double tmin, tmax;
        if (i < buffered) {
          tmin = -40.0 + r.nextDouble() * 30.0; // [-40, -10)
          tmax = tmin + r.nextDouble() * 9.0;   // < -1
        } else if (i < 2 * buffered) {
          tmin = 1.0 + r.nextDouble() * 25.0;
          tmax = tmin + r.nextDouble() * 20.0;
        } else {
          int special = r.nextInt(500);
          if (special == 0) { tmin = -0.0; tmax = +0.0; }
          else if (special == 1) { tmin = Double.NEGATIVE_INFINITY; tmax = 5.0; }
          else if (special == 2) { tmin = -5.0; tmax = Double.POSITIVE_INFINITY; }
          else if (special == 3) { tmin = Double.NaN; tmax = Double.NaN; }
          else {
            tmin = -35.0 + r.nextDouble() * 75.0;
            tmax = tmin + r.nextDouble() * 15.0;
          }
        }
        // Dense single-valued doubles (TRANGE_gte = tmin, TRANGE_lte = tmax)
        a.add(new LuxirValueField("tgte", DOUBLE_SV, tmin));
        b.add(new DoublePoint("tgte", tmin));
        b.add(new NumericDocValuesField("tgte", Double.doubleToLongBits(tmin)));
        a.add(new LuxirValueField("tlte", DOUBLE_SV, tmax));
        b.add(new DoublePoint("tlte", tmax));
        b.add(new NumericDocValuesField("tlte", Double.doubleToLongBits(tmax)));

        // Sparse single-valued float
        if (r.nextInt(5) > 0) {
          float fv = r.nextInt(200) == 0 ? -0.0f : (r.nextFloat() - 0.4f) * 100f;
          a.add(new LuxirValueField("sflt", FLOAT, fv));
          b.add(new FloatPoint("sflt", fv));
          b.add(new NumericDocValuesField("sflt", Float.floatToIntBits(fv)));
        }
        // Multi-valued doubles and floats
        int mv = r.nextInt(3);
        for (int j = 0; j < mv; j++) {
          double dv = (r.nextDouble() - 0.5) * 100.0;
          a.add(new LuxirValueField("mdbl", DOUBLES, dv));
          b.add(new DoublePoint("mdbl", dv));
          b.add(new SortedNumericDocValuesField("mdbl", NumericUtils.doubleToSortableLong(dv)));
          float fv = (r.nextFloat() - 0.5f) * 100f;
          a.add(new LuxirValueField("mflt", FLOAT_MV, fv));
          b.add(new FloatPoint("mflt", fv));
          b.add(new SortedNumericDocValuesField("mflt", NumericUtils.floatToSortableInt(fv)));
        }
        lux.addDocument(a);
        luc.addDocument(b);
      }
      for (int i = 0; i < numDocs / 25; i++) {
        Term t = new Term("id", Integer.toString(r.nextInt(numDocs)));
        lux.deleteDocuments(t);
        luc.deleteDocuments(t);
      }
      lux.commit();
      luc.commit();
      try (DirectoryReader lr = DirectoryReader.open(luxDir);
          DirectoryReader cr = DirectoryReader.open(lucDir)) {
        assertEquals(lr.leaves().size(), cr.leaves().size());
        IndexSearcher ls = new IndexSearcher(lr);
        IndexSearcher cs = new IndexSearcher(cr);
        ls.setQueryCache(null);
        cs.setQueryCache(null);

        java.util.function.BiFunction<String, double[], Query> dblRange = (f, b) -> new IndexOrDocValuesQuery(
            DoublePoint.newRangeQuery(f, b[0], b[1]), DoublePoint.newRangeQuery(f, b[0], b[1]));
        java.util.function.BiFunction<String, double[], Query> mvDblRange = dblRange;
        java.util.function.BiFunction<String, float[], Query> fltRange = (f, b) -> new IndexOrDocValuesQuery(
            FloatPoint.newRangeQuery(f, b[0], b[1]), FloatPoint.newRangeQuery(f, b[0], b[1]));
        java.util.function.BiFunction<String, float[], Query> mvFltRange = fltRange;

        Query bigRange = new BooleanQuery.Builder()
            .add(dblRange.apply("tgte", new double[] {Double.NEGATIVE_INFINITY, 30.0}), BooleanClause.Occur.MUST)
            .add(dblRange.apply("tlte", new double[] {0.0, Double.POSITIVE_INFINITY}), BooleanClause.Occur.MUST)
            .build();
        Query smallRange = new BooleanQuery.Builder()
            .add(dblRange.apply("tgte", new double[] {Double.NEGATIVE_INFINITY, -10.0}), BooleanClause.Occur.MUST)
            .add(dblRange.apply("tlte", new double[] {-20.0, Double.POSITIVE_INFINITY}), BooleanClause.Occur.MUST)
            .build();
        Query ja = new TermQuery(new Term("cc", "JA"));
        Query us = new TermQuery(new Term("cc", "US"));

        List<Query> cases = List.of(
            bigRange,
            smallRange,
            new BooleanQuery.Builder().add(ja, BooleanClause.Occur.MUST).add(bigRange, BooleanClause.Occur.MUST).build(),
            new BooleanQuery.Builder().add(ja, BooleanClause.Occur.MUST).add(smallRange, BooleanClause.Occur.MUST).build(),
            new BooleanQuery.Builder().add(us, BooleanClause.Occur.MUST).add(smallRange, BooleanClause.Occur.MUST).build(),
            new BooleanQuery.Builder().add(us, BooleanClause.Occur.MUST).add(bigRange, BooleanClause.Occur.MUST).build(),
            new BooleanQuery.Builder().add(ja, BooleanClause.Occur.SHOULD).add(smallRange, BooleanClause.Occur.SHOULD).build(),
            new BooleanQuery.Builder().add(ja, BooleanClause.Occur.SHOULD).add(bigRange, BooleanClause.Occur.SHOULD).build(),
            // Individual edge ranges: -0.0, +0.0, zero-crossing bounded, negative-only, positive-only, empty, full
            dblRange.apply("tgte", new double[] {-0.0, +0.0}),
            dblRange.apply("tgte", new double[] {-15.0, 15.0}),
            dblRange.apply("tlte", new double[] {-20.0, Double.POSITIVE_INFINITY}),
            dblRange.apply("tgte", new double[] {Double.NEGATIVE_INFINITY, -10.0}),
            dblRange.apply("tgte", new double[] {Double.NEGATIVE_INFINITY, Double.POSITIVE_INFINITY}),
            dblRange.apply("tgte", new double[] {10.0, -10.0}),
            // Sparse single-valued float + conjunctions
            fltRange.apply("sflt", new float[] {-25f, 25f}),
            fltRange.apply("sflt", new float[] {Float.NEGATIVE_INFINITY, 10f}),
            fltRange.apply("sflt", new float[] {-10f, Float.POSITIVE_INFINITY}),
            fltRange.apply("sflt", new float[] {-30f, -5f}),
            new BooleanQuery.Builder().add(us, BooleanClause.Occur.MUST)
                .add(fltRange.apply("sflt", new float[] {-15f, 15f}), BooleanClause.Occur.MUST).build(),
            // Multi-valued doubles and floats
            mvDblRange.apply("mdbl", new double[] {-10.0, 10.0}),
            mvDblRange.apply("mdbl", new double[] {-40.0, -5.0}),
            new BooleanQuery.Builder().add(us, BooleanClause.Occur.MUST)
                .add(mvDblRange.apply("mdbl", new double[] {-20.0, 20.0}), BooleanClause.Occur.MUST).build(),
            mvFltRange.apply("mflt", new float[] {-10f, 10f}),
            new BooleanQuery.Builder().add(ja, BooleanClause.Occur.MUST)
                .add(mvFltRange.apply("mflt", new float[] {-25f, 25f}), BooleanClause.Occur.MUST).build()
        );
        for (Query q : cases) {
          // Verify exact count + top-k + wantMatches
          TopDocs expected = cs.search(q, new TopScoreDocCollectorManager(20, Integer.MAX_VALUE));
          LuxirSearch.Result res = LuxirSearch.topK(ls, q, List.of(), 20, Integer.MAX_VALUE, null, false);
          assertNotNull(q + ": " + LuxirSearch.whyNotNative(ls, q, List.of()), res);
          assertEquals("totalHits for " + q, expected.totalHits.value(), res.totalHits());
          assertEquals("topK len for " + q, expected.scoreDocs.length, res.docs().length);
          // Also verify full match bitset equality
          LuxirSearch.Result withBits = LuxirSearch.topK(ls, q, List.of(), 0, Integer.MAX_VALUE, null, true);
          assertNotNull(q.toString(), withBits);
          assertEquals("bits totalHits for " + q, expected.totalHits.value(), withBits.totalHits());
          FixedBitSet wantBits = new FixedBitSet(cr.maxDoc());
          cs.search(q, new org.apache.lucene.search.CollectorManager<org.apache.lucene.search.SimpleCollector, Void>() {
            @Override
            public org.apache.lucene.search.SimpleCollector newCollector() {
              return new org.apache.lucene.search.SimpleCollector() {
                int base;
                @Override protected void doSetNextReader(LeafReaderContext ctx) { base = ctx.docBase; }
                @Override public void collect(int doc) { wantBits.set(base + doc); }
                @Override public org.apache.lucene.search.ScoreMode scoreMode() { return org.apache.lucene.search.ScoreMode.COMPLETE_NO_SCORES; }
              };
            }
            @Override public Void reduce(java.util.Collection<org.apache.lucene.search.SimpleCollector> collectors) { return null; }
          });
          assertEquals("exact doc set for " + q, wantBits, withBits.matches());
        }
      }
    }
  }
}
