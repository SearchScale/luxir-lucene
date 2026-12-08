// Copyright 2026 Ishan Chattopadhyaya and luxir-lucene contributors
// SPDX-License-Identifier: Apache-2.0

package org.luxir.lucene.search;

import static org.luxir.lucene.LxlNative.check;

import java.io.IOException;
import java.lang.foreign.Arena;
import java.lang.foreign.MemorySegment;
import java.lang.foreign.ValueLayout;
import java.util.Arrays;
import java.util.List;
import org.apache.lucene.util.BytesRef;
import org.apache.lucene.search.Sort;
import org.apache.lucene.search.SortField;
import org.apache.lucene.index.SortedDocValues;
import org.apache.lucene.index.FieldInfo;
import org.apache.lucene.index.DocValuesType;
import java.util.Comparator;
import java.util.ArrayList;
import java.util.function.Supplier;
import org.apache.lucene.index.IndexReader;
import org.apache.lucene.index.LeafReader;
import org.apache.lucene.index.LeafReaderContext;
import org.apache.lucene.search.BooleanClause;
import org.apache.lucene.search.BooleanQuery;
import org.apache.lucene.search.BoostQuery;
import org.apache.lucene.search.ConstantScoreQuery;
import org.apache.lucene.search.ConstantScoreWeight;
import org.apache.lucene.search.DocIdSetIterator;
import org.apache.lucene.search.IndexOrDocValuesQuery;
import org.apache.lucene.search.IndexSearcher;
import org.apache.lucene.search.MatchNoDocsQuery;
import org.apache.lucene.search.Query;
import org.apache.lucene.search.ScoreMode;
import org.apache.lucene.search.Scorer;
import org.apache.lucene.search.Weight;
import org.apache.lucene.util.FixedBitSet;
import org.luxir.lucene.LxlNative;

/**
 * Top-k with an exact hit count, computed by Luxir in one native call over all segments: an
 * unscored count pass, then a ranking pass that prunes with block-max scores and one competitive
 * floor shared across segments. Term statistics are summed natively. Lucene's collector API cannot express this split
 * (an exact count there means scoring every match), which is where most of Luxir's speed with
 * exact counts comes from.
 */
public final class LuxirSearch {
  private LuxirSearch() {}

  /**
   * Hits sorted by score descending then doc ascending (global doc ids), the exact number of
   * matches, and optionally the set of all matches: as bits, or, when asked for sparse matches and
   * there are few, as {@code matchDocs} (ascending global doc ids) with {@code matches} null.
   */
  public record Result(int[] docs, float[] scores, long totalHits, boolean exactCount, FixedBitSet matches,
      int[] matchDocs) {
    public Result(int[] docs, float[] scores, long totalHits, boolean exactCount, FixedBitSet matches) {
      this(docs, scores, totalHits, exactCount, matches, null);
    }

    public float maxScore() {
      return docs.length == 0 ? Float.NaN : scores[0];
    }
  }

  /**
   * Runs {@code query} natively, restricted to {@code filter} (global doc ids; null for none), or
   * returns null when the query shape or any segment cannot run natively.
   */
  public static Result topK(IndexSearcher searcher, Query query, int k, FixedBitSet filter, boolean wantMatches)
      throws IOException {
    return topK(searcher, query, k, Integer.MAX_VALUE, filter, wantMatches);
  }

  /**
   * As {@link #topK(IndexSearcher, Query, int, FixedBitSet, boolean)}, counting matches exactly
   * only up to {@code max(minExactCount, k)} (Lucene's totalHitsThreshold); beyond that the count
   * is a lower bound and {@link Result#exactCount()} is false.
   */
  public static Result topK(IndexSearcher searcher, Query query, int k, int minExactCount, FixedBitSet filter,
      boolean wantMatches) throws IOException {
    return topK(searcher, query, List.of(), k, minExactCount, filter, wantMatches);
  }

  /**
   * As above, also restricted to every query in {@code filters} (non-scoring, like Solr's fq),
   * which run natively with the query; null if the query or any filter cannot.
   */
  public static Result topK(IndexSearcher searcher, Query query, List<Query> filters, int k, int minExactCount,
      FixedBitSet filter, boolean wantMatches) throws IOException {
    return topK(searcher, query, filters, k, minExactCount, filter, false, wantMatches);
  }

  /**
   * As above; {@code filterCached}: the filter is not modified while it lives (a cached filter's
   * bits), so its native copy is made once and reused by later requests.
   */
  public static Result topK(IndexSearcher searcher, Query query, List<Query> filters, int k, int minExactCount,
      FixedBitSet filter, boolean filterCached, boolean wantMatches) throws IOException {
    return topK(searcher, query, filters, k, minExactCount, filter, filterCached, wantMatches, false);
  }

  /**
   * As above; {@code sparseMatches}: wanted matches that are fewer than one doc in 64 (Solr's
   * threshold for a sorted int doc set) come as {@link Result#matchDocs()} instead of bits.
   */
  public static Result topK(IndexSearcher searcher, Query query, List<Query> filters, int k, int minExactCount,
      FixedBitSet filter, boolean filterCached, boolean wantMatches, boolean sparseMatches) throws IOException {
    try (Arena arena = Arena.ofConfined()) {
      Run r = run(searcher, query, filters, k, minExactCount, filter, filterCached, wantMatches, null,
          wantMatches && sparseMatches, arena);
      if (r != null) {
        return r.result(searcher, r.docs(), r.scores(), r.exact(), wantMatches, sparseMatches);
      }
    }
    if (!wantMatches && filter == null && (filters == null || filters.isEmpty())) {
      Result fast = tryConstantScoreIndexOrDvTopK(searcher, query, k);
      if (fast != null) return fast;
      return tryUniformTermTopK(searcher, query, k);
    }
    return null;
  }

  /**
   * Fast path for standalone non-Luxir {@link TermQuery} queries (e.g. Lucene {@code StrField})
   * where every match receives the exact same score (either wrapped in {@link ConstantScoreQuery},
   * or indexed with {@link org.apache.lucene.index.IndexOptions#DOCS} and no norms) and the reader
   * has no deletions: counts in O(1) via {@code docFreq}, then pulls only the first {@code k}
   * matches in segment order.
   */
  private static Result tryUniformTermTopK(IndexSearcher searcher, Query query, int k) throws IOException {
    if (searcher.getIndexReader().hasDeletions()) return null;
    Query rewritten = searcher.rewrite(query);
    Query q = rewritten;
    boolean constScore = false;
    while (true) {
      if (q instanceof BoostQuery bq) {
        q = bq.getQuery();
      } else if (q instanceof ConstantScoreQuery csq) {
        constScore = true;
        q = csq.getQuery();
      } else {
        break;
      }
    }
    if (!(q instanceof org.apache.lucene.search.TermQuery tq)) return null;
    org.apache.lucene.index.Term term = tq.getTerm();
    List<LeafReaderContext> leaves = searcher.getIndexReader().leaves();
    int[] segCounts = new int[leaves.size()];
    long total = 0;
    for (int i = 0; i < leaves.size(); i++) {
      LeafReader reader = leaves.get(i).reader();
      if (!constScore) {
        org.apache.lucene.index.FieldInfo fi = reader.getFieldInfos().fieldInfo(term.field());
        if (fi != null && (fi.getIndexOptions() != org.apache.lucene.index.IndexOptions.DOCS || fi.hasNorms())) {
          return null;
        }
      }
      int c = reader.docFreq(term);
      segCounts[i] = c;
      total += c;
    }
    if (k <= 0 || total == 0) {
      return new Result(new int[0], new float[0], total, true, null);
    }
    int want = (int) Math.min(k, total);
    int[] docs = new int[want];
    float[] scores = new float[want];
    int got = 0;
    Weight weight = searcher.createWeight(rewritten, ScoreMode.COMPLETE, 1f);
    for (int i = 0; i < leaves.size() && got < want; i++) {
      if (segCounts[i] == 0) continue;
      LeafReaderContext ctx = leaves.get(i);
      Scorer scorer = weight.scorer(ctx);
      if (scorer == null) continue;
      DocIdSetIterator it = scorer.iterator();
      for (int doc = it.nextDoc(); doc != DocIdSetIterator.NO_MORE_DOCS && got < want; doc = it.nextDoc()) {
        docs[got] = ctx.docBase + doc;
        scores[got] = scorer.score();
        got++;
      }
    }
    if (got != want) {
      docs = Arrays.copyOf(docs, got);
      scores = Arrays.copyOf(scores, got);
    }
    return new Result(docs, scores, total, true, null);
  }

  /**
   * Fast path for standalone constant-score {@link IndexOrDocValuesQuery} queries (such as 2D
   * {@code LatLonPoint} box, distance, and polygon queries) whose index weight provides an exact
   * {@link Weight#count(LeafReaderContext)} shortcut: count each segment without decoding doc IDs
   * for interior BKD subtrees, then pull only the first {@code k} matching docs in segment order
   * via doc values (when dense) or the index scorer (when sparse).
   */
  private static Result tryConstantScoreIndexOrDvTopK(IndexSearcher searcher, Query query, int k)
      throws IOException {
    Query q = searcher.rewrite(query);
    float boost = 1f;
    boolean constScore = false;
    while (true) {
      if (q instanceof BoostQuery bq) {
        if (!constScore) boost *= bq.getBoost();
        q = bq.getQuery();
      } else if (q instanceof ConstantScoreQuery csq) {
        constScore = true;
        q = csq.getQuery();
      } else {
        break;
      }
    }
    if (!(q instanceof IndexOrDocValuesQuery iodv)) return null;
    Weight indexWeight = iodv.getIndexQuery().createWeight(searcher, ScoreMode.COMPLETE_NO_SCORES, boost);
    if (!constScore && !(indexWeight instanceof ConstantScoreWeight)) return null;
    List<LeafReaderContext> leaves = searcher.getIndexReader().leaves();
    int[] segCounts = new int[leaves.size()];
    long total = 0;
    for (int i = 0; i < leaves.size(); i++) {
      int c = indexWeight.count(leaves.get(i));
      if (c < 0) return null;
      segCounts[i] = c;
      total += c;
    }
    if (k <= 0 || total == 0) {
      return new Result(new int[0], new float[0], total, true, null);
    }
    int want = (int) Math.min(k, total);
    int[] docs = new int[want];
    float[] scores = new float[want];
    int got = 0;
    Weight dvWeight = null;
    for (int i = 0; i < leaves.size() && got < want; i++) {
      if (segCounts[i] == 0) continue;
      LeafReaderContext ctx = leaves.get(i);
      Scorer scorer;
      if (segCounts[i] >= Math.max(1, ctx.reader().maxDoc() / 1024)) {
        if (dvWeight == null) {
          dvWeight = iodv.getRandomAccessQuery().createWeight(searcher, ScoreMode.COMPLETE_NO_SCORES, boost);
        }
        scorer = dvWeight.scorer(ctx);
      } else {
        scorer = indexWeight.scorer(ctx);
      }
      if (scorer == null) continue;
      DocIdSetIterator it = scorer.iterator();
      for (int doc = it.nextDoc(); doc != DocIdSetIterator.NO_MORE_DOCS && got < want; doc = it.nextDoc()) {
        docs[got] = ctx.docBase + doc;
        scores[got] = boost;
        got++;
      }
    }
    if (got != want) {
      docs = Arrays.copyOf(docs, got);
      scores = Arrays.copyOf(scores, got);
    }
    return new Result(docs, scores, total, true, null);
  }

  /**
   * One native execution: top hits and count, and, with {@code segBits}, each native segment's
   * matches as native words allocated from {@code arena} (valid while it is open). Null if the
   * query or a filter cannot run natively.
   */
  private record Run(int[] docs, float[] scores, long total, boolean exact, NativeMulti multi,
      MemorySegment[] segBits, SegTops tops, int[] listed) {
    Run(int[] docs, float[] scores, long total, boolean exact, NativeMulti multi, MemorySegment[] segBits) {
      this(docs, scores, total, exact, multi, segBits, null, null);
    }

    Run(int[] docs, float[] scores, long total, boolean exact, NativeMulti multi, MemorySegment[] segBits,
        SegTops tops) {
      this(docs, scores, total, exact, multi, segBits, tops, null);
    }

    /** The result with these hits and, if wanted, the matches (see {@link Result}). */
    Result result(IndexSearcher searcher, int[] hits, float[] scores, boolean exact, boolean wantMatches,
        boolean sparseMatches) {
      if (!wantMatches) return new Result(hits, scores, total, exact, null);
      if (listed != null) {
        if (sparseMatches) return new Result(hits, scores, total, exact, null, listed);
        FixedBitSet m = new FixedBitSet(Math.max(1, searcher.getIndexReader().maxDoc()));
        for (int d : listed) m.set(d);
        return new Result(hits, scores, total, exact, m);
      }
      if (sparseMatches && this.exact && total < (searcher.getIndexReader().maxDoc() >> 6) + 5) {
        return new Result(hits, scores, total, exact, null, matchDocs(searcher));
      }
      return new Result(hits, scores, total, exact, matches(searcher));
    }

    /** All matches as ascending index-wide doc ids (the count must be exact). */
    int[] matchDocs(IndexSearcher searcher) {
      int[] out = new int[(int) total];
      if (multi == null) return out;
      List<LeafReaderContext> leaves = searcher.getIndexReader().leaves();
      Integer[] order = new Integer[segBits.length];
      for (int s = 0; s < order.length; s++) order[s] = s;
      Arrays.sort(order, Comparator.comparingInt(s -> multi.leafOfSeg[s]));
      int n = 0;
      long[] chunk = NativeLeaf.scratch(0);
      for (int s : order) {
        LeafReaderContext ctx = leaves.get(multi.leafOfSeg[s]);
        int nwords = FixedBitSet.bits2words(ctx.reader().maxDoc());
        // bulk copies in chunks: per-word segment access is slow until the JIT has compiled it
        for (int start = 0; start < nwords; start += chunk.length) {
          int len = Math.min(chunk.length, nwords - start);
          MemorySegment.copy(segBits[s], ValueLayout.JAVA_LONG, (long) start * Long.BYTES, chunk, 0, len);
          for (int i = 0; i < len; i++) {
            long word = chunk[i];
            int base = ctx.docBase + ((start + i) << 6);
            while (word != 0) {
              out[n++] = base + Long.numberOfTrailingZeros(word);
              word &= word - 1;
            }
          }
        }
      }
      if (n != out.length) throw new IllegalStateException("match count " + total + " but " + n + " matches");
      return out;
    }

    /** All matches, index-wide. */
    FixedBitSet matches(IndexSearcher searcher) {
      FixedBitSet m = new FixedBitSet(Math.max(1, searcher.getIndexReader().maxDoc()));
      if (multi == null) return m;
      List<LeafReaderContext> leaves = searcher.getIndexReader().leaves();
      for (int s = 0; s < segBits.length; s++) {
        LeafReaderContext ctx = leaves.get(multi.leafOfSeg[s]);
        orInto(m, segBits[s], ctx.docBase, ctx.reader().maxDoc());
      }
      return m;
    }
  }

  /** A sort by one column for {@link #run}: each segment's top k by it, instead of hits by score. */
  private record ColumnSort(String field, int kind, boolean reverse, long missing, int k) {}

  /**
   * Per native segment s, its best docs by the sort (segment doc ids) and their keys, best first:
   * {@code counts[s]} of them from {@code s * k} on.
   */
  private record SegTops(int k, int[] counts, int[] docs, long[] keys) {}

  private static Run run(IndexSearcher searcher, Query query, List<Query> filters, int k, int minExactCount,
      FixedBitSet filter, boolean filterCached, boolean wantSegBits, Arena arena) throws IOException {
    return run(searcher, query, filters, k, minExactCount, filter, filterCached, wantSegBits, null, false, arena);
  }

  private static Run run(IndexSearcher searcher, Query query, List<Query> filters, int k, int minExactCount,
      FixedBitSet filter, boolean filterCached, boolean wantSegBits, ColumnSort sort, Arena arena)
      throws IOException {
    return run(searcher, query, filters, k, minExactCount, filter, filterCached, wantSegBits, sort, false, arena);
  }

  /**
   * As above; with {@code sort} (no seg bits), each segment's top {@code sort.k()} (> 0) by the sort
   * column as Luxir finds its matches (no scores, no hits by score), in {@link Run#tops()}.
   */
  /**
   * As above; with {@code listMatches} (and segBits wanted, no sort), matches fewer than one doc in
   * 64 (Solr's sorted int doc set threshold) come as {@link Run#listed()} instead of segment bits,
   * which are then neither allocated nor scanned; more fall back to bits.
   */
  private static Run run(IndexSearcher searcher, Query query, List<Query> filters, int k, int minExactCount,
      FixedBitSet filter, boolean filterCached, boolean wantSegBits, ColumnSort sort, boolean listMatches,
      Arena arena) throws IOException {
    Query rewritten = searcher.rewrite(withFilters(query, filters));
    IndexReader top = searcher.getIndexReader();
    if (rewritten instanceof MatchNoDocsQuery) return new Run(new int[0], new float[0], 0, true, null, null);
    // the filter also as a FILTER clause, so Luxir's planner sees its cost and can lead with it
    Query planned = filter == null ? rewritten : new BooleanQuery.Builder()
        .add(rewritten, BooleanClause.Occur.MUST)
        .add(FilterSlotQuery.INSTANCE, BooleanClause.Occur.FILTER)
        .build();
    LxlQuery.Encoded enc = LxlQuery.encode(planned, searcher, 1f, true, true, true);
    if (enc == null) return null;
    NativeMulti multi = NativeMulti.of(top);
    if (multi == null || !nativeLeaves(multi, top, enc)) return null;
    List<LeafReaderContext> leaves = top.leaves();
    int n = multi.leafOfSeg.length;
    {
      // per segment: live docs and the filter, as the native call's live words and as the filter slot
      NativeLeaf.Words[] liveWords = new NativeLeaf.Words[n];
      for (int s = 0; s < n; s++) {
        LeafReaderContext ctx = leaves.get(multi.leafOfSeg[s]);
        liveWords[s] = filter != null && filterCached
            ? NativeLeaf.cachedLiveAndFilter(ctx, filter, leaves.size())
            : NativeLeaf.liveAndFilter(ctx.reader().getLiveDocs(), filter, ctx.docBase, ctx.reader().maxDoc(), arena);
      }
      int numSlots = enc.ranges().size();
      MemorySegment slotBits = arena.allocate(ValueLayout.ADDRESS, Math.max(1, (long) numSlots * n));
      MemorySegment slotCounts = arena.allocate(ValueLayout.JAVA_INT, Math.max(1, (long) numSlots * n));
      for (int sl = 0; sl < numSlots; sl++) {
        LxlQuery.Range range = enc.ranges().get(sl);
        for (int s = 0; s < n; s++) {
          if (range.isFilter()) {
            NativeLeaf.Words w = liveWords[s];
            slotBits.setAtIndex(ValueLayout.ADDRESS, (long) sl * n + s, w.words());
            slotCounts.setAtIndex(ValueLayout.JAVA_INT, (long) sl * n + s, w.count());
            continue;
          }
          LeafReader leaf = leaves.get(multi.leafOfSeg[s]).reader();
          MemorySegment points = NativeLeaf.nativePoints(leaf, range.field());
          if (points == null) return null; // points not in Luxir format: Lucene evaluates the range
          if (points.equals(MemorySegment.NULL)) continue; // no values here: no match
          int leafMax = leaf.maxDoc();
          MemorySegment words = arena.allocate(ValueLayout.JAVA_LONG, Math.max(1, FixedBitSet.bits2words(leafMax)));
          int card = 0;
          try {
            if (range.values() == null) {
              card = (int) LxlNative.POINTS_RANGE.invokeExact(points, range.lo(), range.hi(), leafMax, words);
            } else {
              // a point set: every value ORed into the same words, counted once
              MemorySegment vals = arena.allocateFrom(ValueLayout.JAVA_LONG, range.values());
              card = (int) LxlNative.POINTS_SET.invokeExact(points, vals, range.values().length, leafMax, words);
            }
          } catch (Throwable t) {
            throw LxlNative.rethrow(t);
          }
          check(card);
          slotBits.setAtIndex(ValueLayout.ADDRESS, (long) sl * n + s, words);
          slotCounts.setAtIndex(ValueLayout.JAVA_INT, (long) sl * n + s, card);
        }
      }
      int numCols = enc.columns().size();
      MemorySegment colStores = arena.allocate(ValueLayout.ADDRESS, Math.max(1, (long) numCols * n));
      MemorySegment colNames = arena.allocate(ValueLayout.ADDRESS, Math.max(1, (long) numCols * n));
      MemorySegment colPoints = arena.allocate(ValueLayout.ADDRESS, Math.max(1, (long) numCols * n));
      MemorySegment colOffsets = arena.allocate(ValueLayout.JAVA_LONG, Math.max(1, (long) numCols * n));
      for (int c = 0; c < numCols; c++) {
        LxlQuery.ColumnRange cr = enc.columns().get(c);
        for (int s = 0; s < n; s++) {
          LeafReader leaf = leaves.get(multi.leafOfSeg[s]).reader();
          NativeLeaf.NativeColumn col = NativeLeaf.nativeColumn(leaf, cr.field());
          if (col == null) return null;
          if (col == NativeLeaf.NO_COLUMN || col.store().equals(MemorySegment.NULL)) continue; // no values here
          long at = (long) c * n + s;
          colStores.setAtIndex(ValueLayout.ADDRESS, at, col.store());
          byte[] name = java.util.Arrays.copyOf(col.column(), col.column().length + 1); // NUL-terminated
          colNames.setAtIndex(ValueLayout.ADDRESS, at, arena.allocateFrom(ValueLayout.JAVA_BYTE, name));
          MemorySegment pts = NativeLeaf.nativePoints(leaf, cr.field());
          if (pts == null) return null;
          colPoints.setAtIndex(ValueLayout.ADDRESS, at, pts); // NULL: no points here
          colOffsets.setAtIndex(ValueLayout.JAVA_LONG, at, cr.pointsOffset());
        }
      }
      MemorySegment q = arena.allocate(enc.bytes().length);
      MemorySegment.copy(enc.bytes(), 0, q, ValueLayout.JAVA_BYTE, 0, enc.bytes().length);
      MemorySegment live = arena.allocate(ValueLayout.ADDRESS, n);
      MemorySegment numLive = arena.allocate(ValueLayout.JAVA_INT, n);
      boolean listing = listMatches && wantSegBits && sort == null;
      for (int s = 0; s < n; s++) {
        LeafReaderContext ctx = leaves.get(multi.leafOfSeg[s]);
        NativeLeaf.Words w = liveWords[s];
        live.setAtIndex(ValueLayout.ADDRESS, s, w == null ? MemorySegment.NULL : w.words());
        numLive.setAtIndex(ValueLayout.JAVA_INT, s, w == null ? ctx.reader().maxDoc() : w.count());
      }
      MemorySegment bits = MemorySegment.NULL;
      MemorySegment[] segBits = new MemorySegment[n];
      if (wantSegBits && !listing) {
        bits = segmentBits(leaves, multi, segBits, arena);
      }
      if (sort != null) {
        return runSorted(multi, leaves, q, enc.bytes().length, live, numLive, numSlots, slotBits, slotCounts, numCols,
            colStores, colNames, colPoints, colOffsets, sort, arena);
      }
      MemorySegment segsOut = arena.allocate(ValueLayout.JAVA_INT, Math.max(1, k));
      MemorySegment docsOut = arena.allocate(ValueLayout.JAVA_INT, Math.max(1, k));
      MemorySegment scoresOut = arena.allocate(ValueLayout.JAVA_FLOAT, Math.max(1, k));
      MemorySegment totalOut = arena.allocate(ValueLayout.JAVA_LONG);
      MemorySegment exactOut = arena.allocate(ValueLayout.JAVA_INT);
      long limit = minExactCount == Integer.MAX_VALUE ? -1 : Math.max(1, Math.max(minExactCount, k));
      // fewer than (maxDoc >> 6) + 5, as result() keeps sparse matches
      int listCap = listing ? (searcher.getIndexReader().maxDoc() >> 6) + 4 : 0;
      MemorySegment listedDocs = listing ? arena.allocate(ValueLayout.JAVA_INT, listCap) : MemorySegment.NULL;
      MemorySegment segCounts = listing ? arena.allocate(ValueLayout.JAVA_INT, Math.max(1, n)) : MemorySegment.NULL;
      MemorySegment resume = listing ? arena.allocate(ValueLayout.JAVA_INT, 2) : MemorySegment.NULL;
      int got;
      try {
        got = (int) LxlNative.MULTI_TOP_K.invokeExact(multi.handle, q, (long) enc.bytes().length, live, numLive, k,
            limit, segsOut, docsOut, scoresOut, totalOut, exactOut, bits, numSlots, slotBits, slotCounts, numCols,
            colStores, colNames, colPoints, colOffsets, listedDocs, listCap, segCounts, resume);
        if (got == LxlNative.MATCHES_OVERFLOW) {
          // too many to list: each segment's bits after all, the listed ones and on from where listing stopped
          listing = false;
          bits = segmentBits(leaves, multi, segBits, arena);
          got = (int) LxlNative.MULTI_TOP_K.invokeExact(multi.handle, q, (long) enc.bytes().length, live, numLive,
              k, limit, segsOut, docsOut, scoresOut, totalOut, exactOut, bits, numSlots, slotBits, slotCounts,
              numCols, colStores, colNames, colPoints, colOffsets, listedDocs, listCap, segCounts, resume);
        }
      } catch (Throwable t) {
        throw LxlNative.rethrow(t);
      }
      check(got);
      int[] docs = new int[got];
      float[] scores = new float[got];
      for (int i = 0; i < got; i++) {
        int leaf = multi.leafOfSeg[segsOut.getAtIndex(ValueLayout.JAVA_INT, i)];
        docs[i] = leaves.get(leaf).docBase + docsOut.getAtIndex(ValueLayout.JAVA_INT, i);
        scores[i] = scoresOut.getAtIndex(ValueLayout.JAVA_FLOAT, i);
      }
      long total = totalOut.get(ValueLayout.JAVA_LONG, 0);
      boolean exact = exactOut.get(ValueLayout.JAVA_INT, 0) != 0;
      if (listing) {
        return new Run(docs, scores, total, exact, multi, null, null, listed(leaves, multi, listedDocs, segCounts));
      }
      return new Run(docs, scores, total, exact, multi, wantSegBits ? segBits : null);
    }
  }

  /** Zeroed match bits for each native segment, and the native array of them. */
  private static MemorySegment segmentBits(List<LeafReaderContext> leaves, NativeMulti multi, MemorySegment[] segBits,
      Arena arena) {
    int n = segBits.length;
    MemorySegment bits = arena.allocate(ValueLayout.ADDRESS, Math.max(1, n));
    for (int s = 0; s < n; s++) {
      int leafMax = leaves.get(multi.leafOfSeg[s]).reader().maxDoc();
      segBits[s] = arena.allocate(ValueLayout.JAVA_LONG, Math.max(1, FixedBitSet.bits2words(leafMax)));
      bits.setAtIndex(ValueLayout.ADDRESS, s, segBits[s]);
    }
    return bits;
  }

  /** The listed matches (segment-local, in native segment order) as ascending index-wide docs. */
  private static int[] listed(List<LeafReaderContext> leaves, NativeMulti multi, MemorySegment listedDocs,
      MemorySegment segCounts) {
    int n = multi.leafOfSeg.length;
    int[] start = new int[n + 1];
    for (int s = 0; s < n; s++) start[s + 1] = start[s] + segCounts.getAtIndex(ValueLayout.JAVA_INT, s);
    int[] local = new int[start[n]];
    MemorySegment.copy(listedDocs, ValueLayout.JAVA_INT, 0, local, 0, local.length);
    Integer[] order = new Integer[n];
    for (int s = 0; s < n; s++) order[s] = s;
    Arrays.sort(order, Comparator.comparingInt(s -> multi.leafOfSeg[s]));
    int[] out = new int[local.length];
    int at = 0;
    for (int s : order) {
      int base = leaves.get(multi.leafOfSeg[s]).docBase;
      for (int i = start[s]; i < start[s + 1]; i++) out[at++] = base + local[i];
    }
    return out;
  }

  private static Run runSorted(NativeMulti multi, List<LeafReaderContext> leaves, MemorySegment q, int qlen,
      MemorySegment live, MemorySegment numLive, int numSlots, MemorySegment slotBits, MemorySegment slotCounts,
      int numCols, MemorySegment colStores, MemorySegment colNames, MemorySegment colPoints, MemorySegment colOffsets,
      ColumnSort sort, Arena arena) {
    int n = multi.leafOfSeg.length;
    int k = sort.k();
    MemorySegment sortStores = arena.allocate(ValueLayout.ADDRESS, Math.max(1, n));
    MemorySegment sortCols = arena.allocate(ValueLayout.ADDRESS, Math.max(1, n));
    for (int s = 0; s < n; s++) {
      NativeLeaf.NativeColumn col = NativeLeaf.nativeColumn(leaves.get(multi.leafOfSeg[s]).reader(), sort.field());
      if (col == null) return null;
      if (col == NativeLeaf.NO_COLUMN || col.store().equals(MemorySegment.NULL)) continue; // missing key here
      sortStores.setAtIndex(ValueLayout.ADDRESS, s, col.store());
      byte[] name = Arrays.copyOf(col.column(), col.column().length + 1); // NUL-terminated
      sortCols.setAtIndex(ValueLayout.ADDRESS, s, arena.allocateFrom(ValueLayout.JAVA_BYTE, name));
    }
    MemorySegment counts = arena.allocate(ValueLayout.JAVA_INT, Math.max(1, n));
    MemorySegment docs = arena.allocate(ValueLayout.JAVA_INT, Math.max(1, (long) n * k));
    MemorySegment keys = arena.allocate(ValueLayout.JAVA_LONG, Math.max(1, (long) n * k));
    MemorySegment totalOut = arena.allocate(ValueLayout.JAVA_LONG);
    try {
      check((int) LxlNative.MULTI_TOP_K_SORTED.invokeExact(multi.handle, q, (long) qlen, live, numLive, numSlots,
          slotBits, slotCounts, numCols, colStores, colNames, colPoints, colOffsets, sortStores, sortCols, sort.kind(),
          k, sort.reverse() ? 1 : 0, sort.missing(), counts, docs, keys, totalOut));
    } catch (Throwable t) {
      throw LxlNative.rethrow(t);
    }
    SegTops tops = new SegTops(k, counts.toArray(ValueLayout.JAVA_INT), docs.toArray(ValueLayout.JAVA_INT),
        keys.toArray(ValueLayout.JAVA_LONG));
    return new Run(new int[0], new float[0], totalOut.get(ValueLayout.JAVA_LONG, 0), true, multi, null, tops);
  }

  /**
   * Whether {@link #topKSorted} can sort by {@code sf}: a plain single-valued sort on a field whose
   * doc values are native in every segment (numeric types on NUMERIC, strings on SORTED).
   */
  public static boolean sortSupported(IndexSearcher searcher, SortField sf) {
    if (sf.getClass() != SortField.class || sf.getField() == null) return false;
    DocValuesType want = switch (sf.getType()) {
      case INT, LONG, FLOAT, DOUBLE -> DocValuesType.NUMERIC;
      case STRING -> DocValuesType.SORTED;
      default -> null;
    };
    if (want == null) return false;
    for (LeafReaderContext ctx : searcher.getIndexReader().leaves()) {
      FieldInfo fi = ctx.reader().getFieldInfos().fieldInfo(sf.getField());
      if (fi == null) continue; // no values in this segment: every doc takes the missing value
      if (fi.getDocValuesType() != want) return false;
      NativeLeaf.NativeColumn col = NativeLeaf.nativeColumn(ctx.reader(), sf.getField());
      if (col == null || col.multi()) return false;
    }
    return true;
  }

  /**
   * The top {@code k} matches of the query (and filters) by one field, ties by doc id, computed
   * natively: Luxir finds the matches, then each segment's best k by its column; Java merges.
   * Scores are not computed (NaN). Null if the query, a filter or the sort cannot run natively.
   */
  public static Result topKSorted(IndexSearcher searcher, Query query, List<Query> filters, SortField sf, int k,
      FixedBitSet filter, boolean wantMatches) throws IOException {
    return topKSorted(searcher, query, filters, sf, k, filter, false, wantMatches);
  }

  /** As above; {@code filterCached} as for {@link #topK}. */
  public static Result topKSorted(IndexSearcher searcher, Query query, List<Query> filters, SortField sf, int k,
      FixedBitSet filter, boolean filterCached, boolean wantMatches) throws IOException {
    return topKSorted(searcher, query, filters, sf, k, filter, filterCached, wantMatches, false);
  }

  /** As above; {@code sparseMatches} as for {@link #topK}. */
  public static Result topKSorted(IndexSearcher searcher, Query query, List<Query> filters, SortField sf, int k,
      FixedBitSet filter, boolean filterCached, boolean wantMatches, boolean sparseMatches) throws IOException {
    if (!sortSupported(searcher, sf)) return null;
    try (Arena arena = Arena.ofConfined()) {
      // without the match set, each segment's top k is kept as Luxir finds the matches
      ColumnSort sort = wantMatches || k <= 0 ? null
          : new ColumnSort(sf.getField(), sortKind(sf), sf.getReverse(), missingKey(sf), k);
      Run all = run(searcher, query, filters, 0, Integer.MAX_VALUE, filter, filterCached, sort == null, sort, arena);
      if (all == null) return null;
      return sorted(searcher, all, sf, k, wantMatches, sparseMatches, arena);
    }
  }

  private static Result sorted(IndexSearcher searcher, Run all, SortField sf, int k, boolean wantMatches,
      boolean sparseMatches, Arena arena) throws IOException {
    int kind = sortKind(sf);
    boolean string = sf.getType() == SortField.Type.STRING;
    boolean reverse = sf.getReverse();
    long missing = missingKey(sf);
    List<Candidate> cands = new ArrayList<>();
    if (k > 0 && all.total() > 0 && all.multi() != null && all.tops() != null) {
      List<LeafReaderContext> leaves = searcher.getIndexReader().leaves();
      SegTops tops = all.tops();
      for (int s = 0; s < tops.counts().length; s++) {
        LeafReaderContext ctx = leaves.get(all.multi().leafOfSeg[s]);
        SortedDocValues terms = string && tops.counts()[s] > 0 ? ctx.reader().getSortedDocValues(sf.getField()) : null;
        for (int i = s * tops.k(); i < s * tops.k() + tops.counts()[s]; i++) {
          long key = tops.keys()[i];
          BytesRef term = null;
          if (string && terms != null && key >= 0 && key != Long.MAX_VALUE) {
            term = BytesRef.deepCopyOf(terms.lookupOrd((int) key));
          }
          cands.add(new Candidate(ctx.docBase + tops.docs()[i], key, term));
        }
      }
    } else if (k > 0 && all.total() > 0 && all.multi() != null) {
      List<LeafReaderContext> leaves = searcher.getIndexReader().leaves();
      {
        MemorySegment docsOut = arena.allocate(ValueLayout.JAVA_INT, k);
        MemorySegment keysOut = arena.allocate(ValueLayout.JAVA_LONG, k);
        for (int s = 0; s < all.segBits().length; s++) {
          LeafReaderContext ctx = leaves.get(all.multi().leafOfSeg[s]);
          int leafMax = ctx.reader().maxDoc();
          // the segment's match count is not known here; the total only picks the column iterator
          NativeLeaf.Words m = new NativeLeaf.Words(all.segBits()[s], (int) Math.min(all.total(), leafMax));
          NativeLeaf.NativeColumn col = NativeLeaf.nativeColumn(ctx.reader(), sf.getField());
          if (col == null) return null;
          if (col == NativeLeaf.NO_COLUMN || col.store().equals(MemorySegment.NULL)) {
            // no values here: the lowest matching docs, all with the missing key
            int taken = 0;
            for (int w = 0; taken < k && w < FixedBitSet.bits2words(leafMax); w++) {
              long word = m.words().getAtIndex(ValueLayout.JAVA_LONG, w);
              while (word != 0 && taken < k) {
                int d = (w << 6) + Long.numberOfTrailingZeros(word);
                word &= word - 1;
                cands.add(new Candidate(ctx.docBase + d, missing, null));
                taken++;
              }
            }
            continue;
          }
          MemorySegment name = arena.allocateFrom(ValueLayout.JAVA_BYTE, col.column());
          int got;
          try {
            got = (int) LxlNative.COLUMN_TOP_K.invokeExact(col.store(), name, col.column().length, kind, m.words(),
                m.count(), leafMax, k, reverse ? 1 : 0, missing, docsOut, keysOut);
          } catch (Throwable t) {
            throw LxlNative.rethrow(t);
          }
          check(got);
          SortedDocValues terms = string ? ctx.reader().getSortedDocValues(sf.getField()) : null;
          for (int i = 0; i < got; i++) {
            long key = keysOut.getAtIndex(ValueLayout.JAVA_LONG, i);
            BytesRef term = null;
            if (string && key >= 0 && key != Long.MAX_VALUE) term = BytesRef.deepCopyOf(terms.lookupOrd((int) key));
            cands.add(new Candidate(ctx.docBase + docsOut.getAtIndex(ValueLayout.JAVA_INT, i), key, term));
          }
        }
      }
    }
    Comparator<Candidate> byValue = string
        ? (a, b) -> {
          int ra = a.term != null ? 1 : a.key < 0 ? 0 : 2, rb = b.term != null ? 1 : b.key < 0 ? 0 : 2;
          return ra != rb ? Integer.compare(ra, rb) : ra == 1 ? a.term.compareTo(b.term) : 0;
        }
        : (a, b) -> Long.compare(a.key, b.key);
    Comparator<Candidate> order = (reverse ? byValue.reversed() : byValue).thenComparingInt(c -> c.doc);
    cands.sort(order);
    int n = Math.min(k, cands.size());
    int[] docs = new int[n];
    float[] scores = new float[n];
    for (int i = 0; i < n; i++) {
      docs[i] = cands.get(i).doc;
      scores[i] = Float.NaN;
    }
    return all.result(searcher, docs, scores, true, wantMatches, sparseMatches);
  }

  private record Candidate(int doc, long key, BytesRef term) {}

  /**
   * Whether {@link #topKSorted(IndexSearcher, Query, List, Sort, int, FixedBitSet, boolean, boolean,
   * boolean)} can sort by {@code sort}: up to {@link LxlNative#MAX_SORT_KEYS} fields, each as
   * {@link #sortSupported(IndexSearcher, SortField)}.
   */
  public static boolean sortSupported(IndexSearcher searcher, Sort sort) {
    SortField[] fields = sort.getSort();
    if (fields.length == 0 || fields.length > LxlNative.MAX_SORT_KEYS) return false;
    for (SortField sf : fields) {
      if (!sortSupported(searcher, sf)) return false;
    }
    return true;
  }

  /**
   * The top {@code k} matches by the fields of {@code sort} in turn, ties by doc id, computed
   * natively (one field: as {@link #topKSorted(IndexSearcher, Query, List, SortField, int,
   * FixedBitSet, boolean, boolean, boolean)}; more: Luxir finds the matches, then each segment's
   * best k by its columns; Java merges). Scores are not computed (NaN). Null if the query, a filter
   * or the sort cannot run natively.
   */
  public static Result topKSorted(IndexSearcher searcher, Query query, List<Query> filters, Sort sort, int k,
      FixedBitSet filter, boolean filterCached, boolean wantMatches, boolean sparseMatches) throws IOException {
    SortField[] fields = sort.getSort();
    if (fields.length == 1) {
      return topKSorted(searcher, query, filters, fields[0], k, filter, filterCached, wantMatches, sparseMatches);
    }
    if (!sortSupported(searcher, sort)) return null;
    try (Arena arena = Arena.ofConfined()) {
      Run all = run(searcher, query, filters, 0, Integer.MAX_VALUE, filter, filterCached, true, null, arena);
      if (all == null) return null;
      List<MultiCandidate> cands = new ArrayList<>();
      if (k > 0 && all.total() > 0 && all.multi() != null) {
        int n = fields.length;
        List<LeafReaderContext> leaves = searcher.getIndexReader().leaves();
        MemorySegment docsOut = arena.allocate(ValueLayout.JAVA_INT, k);
        MemorySegment keysOut = arena.allocate(ValueLayout.JAVA_LONG, (long) k * n);
        MemorySegment stores = arena.allocate(ValueLayout.ADDRESS, n);
        MemorySegment names = arena.allocate(ValueLayout.ADDRESS, n);
        MemorySegment nameLens = arena.allocate(ValueLayout.JAVA_INT, n);
        MemorySegment kinds = arena.allocate(ValueLayout.JAVA_INT, n);
        MemorySegment reverses = arena.allocate(ValueLayout.JAVA_INT, n);
        MemorySegment missings = arena.allocate(ValueLayout.JAVA_LONG, n);
        for (int i = 0; i < n; i++) {
          kinds.setAtIndex(ValueLayout.JAVA_INT, i, sortKind(fields[i]));
          reverses.setAtIndex(ValueLayout.JAVA_INT, i, fields[i].getReverse() ? 1 : 0);
          missings.setAtIndex(ValueLayout.JAVA_LONG, i, missingKey(fields[i]));
        }
        for (int s = 0; s < all.segBits().length; s++) {
          LeafReaderContext ctx = leaves.get(all.multi().leafOfSeg[s]);
          int leafMax = ctx.reader().maxDoc();
          SortedDocValues[] terms = new SortedDocValues[n];
          for (int i = 0; i < n; i++) {
            NativeLeaf.NativeColumn col = NativeLeaf.nativeColumn(ctx.reader(), fields[i].getField());
            if (col == null) return null;
            boolean none = col == NativeLeaf.NO_COLUMN || col.store().equals(MemorySegment.NULL);
            stores.setAtIndex(ValueLayout.ADDRESS, i, none ? MemorySegment.NULL : col.store());
            names.setAtIndex(ValueLayout.ADDRESS, i,
                none ? MemorySegment.NULL : arena.allocateFrom(ValueLayout.JAVA_BYTE, col.column()));
            nameLens.setAtIndex(ValueLayout.JAVA_INT, i, none ? 0 : col.column().length);
            if (!none && fields[i].getType() == SortField.Type.STRING) {
              terms[i] = ctx.reader().getSortedDocValues(fields[i].getField());
            }
          }
          // the segment's match count is not known here; the total only picks the column iterators
          NativeLeaf.Words m = new NativeLeaf.Words(all.segBits()[s], (int) Math.min(all.total(), leafMax));
          int got;
          try {
            got = (int) LxlNative.COLUMNS_TOP_K.invokeExact(n, stores, names, nameLens, kinds, reverses, missings,
                m.words(), m.count(), leafMax, k, docsOut, keysOut);
          } catch (Throwable t) {
            throw LxlNative.rethrow(t);
          }
          check(got);
          for (int j = 0; j < got; j++) {
            long[] keys = new long[n];
            BytesRef[] strs = new BytesRef[n];
            for (int i = 0; i < n; i++) {
              keys[i] = keysOut.getAtIndex(ValueLayout.JAVA_LONG, (long) j * n + i);
              if (terms[i] != null && keys[i] >= 0 && keys[i] != Long.MAX_VALUE) {
                strs[i] = BytesRef.deepCopyOf(terms[i].lookupOrd((int) keys[i]));
              }
            }
            cands.add(new MultiCandidate(ctx.docBase + docsOut.getAtIndex(ValueLayout.JAVA_INT, j), keys, strs));
          }
        }
      }
      Comparator<MultiCandidate> order = null;
      for (int i = 0; i < fields.length; i++) {
        int f = i;
        boolean string = fields[i].getType() == SortField.Type.STRING;
        Comparator<MultiCandidate> byValue = string
            ? (a, b) -> {
              // missing first (ord -1) or last (MAX_VALUE) around the values, as in sorted()
              int ra = a.terms[f] != null ? 1 : a.keys[f] < 0 ? 0 : 2;
              int rb = b.terms[f] != null ? 1 : b.keys[f] < 0 ? 0 : 2;
              return ra != rb ? Integer.compare(ra, rb) : ra == 1 ? a.terms[f].compareTo(b.terms[f]) : 0;
            }
            : (a, b) -> Long.compare(a.keys[f], b.keys[f]);
        if (fields[i].getReverse()) byValue = byValue.reversed();
        order = order == null ? byValue : order.thenComparing(byValue);
      }
      cands.sort(order.thenComparingInt(c -> c.doc));
      int n = Math.min(k, cands.size());
      int[] docs = new int[n];
      float[] scores = new float[n];
      for (int i = 0; i < n; i++) {
        docs[i] = cands.get(i).doc;
        scores[i] = Float.NaN;
      }
      return all.result(searcher, docs, scores, true, wantMatches, sparseMatches);
    }
  }

  private record MultiCandidate(int doc, long[] keys, BytesRef[] terms) {}

  /** How the sort's column keys order (see {@link LxlNative#SORT_LONG}). */
  private static int sortKind(SortField sf) {
    return switch (sf.getType()) {
      case FLOAT -> LxlNative.SORT_FLOAT_BITS;
      case DOUBLE -> LxlNative.SORT_DOUBLE_BITS;
      default -> LxlNative.SORT_LONG;
    };
  }

  /** The sortable key of the sort's missing value (Lucene's defaults: 0, strings first). */
  private static long missingKey(SortField sf) {
    Object mv = sf.getMissingValue();
    return switch (sf.getType()) {
      case STRING -> mv == SortField.STRING_LAST ? Long.MAX_VALUE : -1L;
      case INT -> mv == null ? 0 : ((Number) mv).intValue();
      case LONG -> mv == null ? 0 : ((Number) mv).longValue();
      case FLOAT -> {
        int bits = Float.floatToIntBits(mv == null ? 0f : ((Number) mv).floatValue());
        yield bits ^ ((bits >> 31) & 0x7fffffff);
      }
      case DOUBLE -> {
        long bits = Double.doubleToLongBits(mv == null ? 0d : ((Number) mv).doubleValue());
        yield bits ^ ((bits >> 63) & 0x7fffffffffffffffL);
      }
      default -> throw new IllegalArgumentException(sf.toString());
    };
  }

  /** Whether every leaf can run the encoded query natively in {@code multi}. */
  private static boolean nativeLeaves(NativeMulti multi, IndexReader top, LxlQuery.Encoded enc) throws IOException {
    for (String f : enc.fields()) {
      if (multi.mixedNames(f)) return false;
    }
    List<LeafReaderContext> leaves = top.leaves();
    for (int i = 0; i < leaves.size(); i++) {
      LeafReaderContext ctx = leaves.get(i);
      // match-all and range clauses can match in any segment: every one must be native
      if (enc.fieldless() && multi.segOfLeaf[i] < 0 && ctx.reader().maxDoc() > 0) return false;
      Supplier<MemorySegment> r = NativeLeaf.reader(ctx.reader(), enc);
      if (r == null) {
        if (!NativeLeaf.empty(ctx.reader(), enc.fields())) return false;
      } else if (r.get().address() != multi.readerOfLeaf[i]) {
        return false;
      }
      for (LxlQuery.Range range : enc.ranges()) {
        if (range.isFilter()) continue; // the caller's bits
        if (NativeLeaf.nativePoints(ctx.reader(), range.field()) == null) return false;
      }
      for (LxlQuery.ColumnRange col : enc.columns()) {
        if (NativeLeaf.nativeColumn(ctx.reader(), col.field()) == null) return false;
        if (NativeLeaf.nativePoints(ctx.reader(), col.field()) == null) return false;
      }
    }
    return true;
  }

  /** The query restricted by non-scoring filters (FILTER clauses), or the query itself. */
  static Query withFilters(Query query, List<Query> filters) {
    if (filters.isEmpty()) return query;
    BooleanQuery.Builder b = new BooleanQuery.Builder().add(query, BooleanClause.Occur.MUST);
    for (Query f : filters) b.add(f, BooleanClause.Occur.FILTER);
    return b.build();
  }

  /** Whether {@code filter}, alone, can run natively as a filter of {@link #topK}. */
  public static boolean nativeFilter(IndexSearcher searcher, Query filter) throws IOException {
    Query rewritten = searcher.rewrite(filter);
    if (rewritten instanceof MatchNoDocsQuery) return true;
    LxlQuery.Encoded enc = LxlQuery.probe(rewritten, searcher, false, true, true);
    if (enc == null) return false;
    NativeMulti multi = NativeMulti.of(searcher.getIndexReader());
    return multi != null && nativeLeaves(multi, searcher.getIndexReader(), enc);
  }

  /**
   * Why {@link #topK} would return null for this query with these filters, or null if it would run
   * natively.
   */
  public static String whyNotNative(IndexSearcher searcher, Query query, List<Query> filters) throws IOException {
    Query rewritten = searcher.rewrite(withFilters(query, filters));
    if (rewritten instanceof MatchNoDocsQuery) return null;
    LxlQuery.Encoded enc = LxlQuery.encode(rewritten, searcher, 1f, true, true, true);
    if (enc == null) {
      return "query not supported natively (" + rewritten.getClass().getSimpleName() + ", similarity "
          + searcher.getSimilarity() + "): " + rewritten;
    }
    for (LeafReaderContext ctx : searcher.getIndexReader().leaves()) {
      if (NativeLeaf.reader(ctx.reader(), enc) == null && !NativeLeaf.empty(ctx.reader(), enc.fields())) {
        org.apache.lucene.index.LeafReader base = NativeLeaf.unwrap(ctx.reader());
        StringBuilder sb = new StringBuilder("segment " + ctx.ord + " (" + base.getClass().getSimpleName() + ")");
        for (String f : enc.fields()) {
          org.apache.lucene.index.Terms t = base.terms(f);
          sb.append(' ').append(f).append('=').append(t == null ? "absent" : t.getClass().getSimpleName());
        }
        return sb.append(" is not in Luxir format").toString();
      }
    }
    return null;
  }

  /**
   * Declares a FilterLeafReader subclass that does not change documents, terms or postings (it
   * only adds checks or doc values), so native execution may look through it to the segment.
   */
  public static void registerTransparentWrapper(Class<? extends org.apache.lucene.index.FilterLeafReader> wrapper) {
    NativeLeaf.registerTransparentWrapper(wrapper);
  }

  /** Exact count of a leaf's matches (its live docs only). */
  static long countLeaf(Supplier<MemorySegment> reader, LeafReaderContext ctx, byte[] query) {
    try (Arena arena = Arena.ofConfined()) {
      int leafMax = ctx.reader().maxDoc();
      NativeLeaf.Words live = NativeLeaf.live(ctx.reader().getLiveDocs(), leafMax);
      MemorySegment q = arena.allocate(query.length);
      MemorySegment.copy(query, 0, q, ValueLayout.JAVA_BYTE, 0, query.length);
      MemorySegment totalOut = arena.allocate(ValueLayout.JAVA_LONG);
      MemorySegment liveWords = live == null ? MemorySegment.NULL : live.words();
      int rc = (int) LxlNative.TOP_K.invokeExact(reader.get(), q, (long) query.length,
          liveWords, live == null ? leafMax : live.count(),
          0, -Float.MAX_VALUE, 1, MemorySegment.NULL, MemorySegment.NULL, totalOut, MemorySegment.NULL);
      check(rc);
      return totalOut.get(ValueLayout.JAVA_LONG, 0);
    } catch (Throwable t) {
      throw LxlNative.rethrow(t);
    }
  }

  // ORs a segment's match words into the index-wide set at docBase, a word at a time.
  static void orInto(FixedBitSet global, MemorySegment leafBits, int docBase, int leafMax) {
    long[] g = global.getBits();
    int shift = docBase & 63;
    int base = docBase >>> 6;
    int nwords = FixedBitSet.bits2words(leafMax);
    // bulk copies in chunks: per-word segment access is slow until the JIT has compiled it
    long[] chunk = NativeLeaf.scratch(0);
    for (int start = 0; start < nwords; start += chunk.length) {
      int len = Math.min(chunk.length, nwords - start);
      MemorySegment.copy(leafBits, ValueLayout.JAVA_LONG, (long) start * Long.BYTES, chunk, 0, len);
      for (int i = 0; i < len; i++) {
        long word = chunk[i];
        if (word == 0) continue;
        int w = start + i;
        g[base + w] |= word << shift;
        if (shift != 0 && base + w + 1 < g.length) g[base + w + 1] |= word >>> (64 - shift);
      }
    }
  }

}
