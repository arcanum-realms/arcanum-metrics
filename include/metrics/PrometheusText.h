#pragma once
// Prometheus text rendering as a pure function into a caller buffer: it opens no sockets and allocates nothing.
// The caller samples the RateTracker once per scrape (`rates.sample(reader, nowNs)`); render only reads.
//
// Series (the label text is emitted as one quoted, escaped label value; reg_id is the slot's unique regId):
//   metrics_counter{type="<typeId>",reg_id="<regId>",label="<label>"} <total>
//   metrics_gauge{...} <level>
//   metrics_rate_per_second{...} <rate>        counters that have a rate for that regId only
// Each family is preceded by its # HELP and # TYPE lines.
#include "metrics/Families.h"
#include "metrics/Histogram.h"
#include "metrics/Labels.h"
#include "metrics/MetricsLayout.h"
#include "metrics/MetricsReader.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace metrics {

struct RenderResult {
    size_t length;  // bytes written; never more than the buffer holds
    bool overflow;  // the text did not fit: the buffer content is unspecified, retry with a bigger buffer
    // renderNamed: what was left out, never silently: series with an invalid label set; histogram bases that are
    // incomplete or whose writers disagree (one per base); sum slots with no bucket base; series of a family name
    // published under several typeIds (only the lowest typeId prints); the bases of a histogram whose sum type is
    // another family's type or also another histogram's sum type.
    uint32_t skipped = 0;
    bool scratchShort = false;  // renderNamed: more live slots than scratch
    // renderNamed: live slots of a type no family describes, dropped (not printed, not in skipped). Always 0 with
    // NamedOptions::genericUndescribed.
    uint32_t undescribed = 0;
    uint32_t liveSeen = 0;  // renderNamed: live slots found in the file (all of them, also when scratch was short)
};

struct NamedOptions {
    // Print undescribed slots in the generic metrics_counter / metrics_gauge form of render(). That form carries
    // reg_id, so every slot reuse starts a new series: leave it off unless the series are meant to be one-offs.
    bool genericUndescribed = false;
};

// Caller-owned working space of renderNamed (equal sizes): one Live per live slot and the sort order over them.
struct NamedScratch {
    std::span<Live> live;
    std::span<int32_t> order;
};

class PrometheusText {
public:
    // One write pass per family straight into `out` (a family must be one contiguous group, so the reader is
    // scanned once per family). There is no count pass, so the length can never disagree with what was written.
    template <class Reader, int32_t Capacity, int32_t Window>
    [[nodiscard]] static RenderResult render(const Reader& reader, const RateTracker<Capacity, Window>& rates,
                                             std::span<char> out) noexcept {
        Sink s{out.data(), out.size(), 0, false};
        s.put("# HELP metrics_counter Monotonic total of a slot, by type id, registration id and label.\n"
              "# TYPE metrics_counter counter\n");
        reader.forEachLive([&](const Live& l) {
            if (l.kind != MetricKind::Counter || l.typeId == kFamilyDescriptorType) return;
            series(s, "metrics_counter", l);
            s.putNumber(l.value);
            s.putChar('\n');
        });
        s.put("# HELP metrics_gauge Level of a slot, by type id, registration id and label.\n"
              "# TYPE metrics_gauge gauge\n");
        reader.forEachLive([&](const Live& l) {
            if (l.kind != MetricKind::Gauge || l.typeId == kFamilyDescriptorType) return;  // descriptors are not metrics
            series(s, "metrics_gauge", l);
            s.putNumber(l.value);
            s.putChar('\n');
        });
        s.put("# HELP metrics_rate_per_second Per-second rate of a counter between the reader's last two samples.\n"
              "# TYPE metrics_rate_per_second gauge\n");
        reader.forEachLive([&](const Live& l) {
            if (l.kind != MetricKind::Counter || l.typeId == kFamilyDescriptorType) return;
            const auto rate = rates.perSecond(l.slot, l.regId);  // keyed by regId: never a previous owner's rate
            if (!rate) return;
            series(s, "metrics_rate_per_second", l);
            s.putNumber(*rate);
            s.putChar('\n');
        });
        return RenderResult{s.len, s.overflow};
    }

    // Named rendering (plan 07g). The live slots are copied into scratch.live and sorted by (typeId, label, key).
    // Slots of one family with the same label are one series: counters are summed, gauges summed or maxed per the
    // family. Families print in typeId order, each with # HELP (when not empty) and # TYPE once. Descriptor slots
    // are never printed. Slots of no family (and not a histogram's sum type) are dropped and counted in
    // `undescribed`, or with opts.genericUndescribed printed afterwards in the generic form of render(). A series whose
    // label is not a valid label set (isValidLabelSet) is skipped and counted. A family name published
    // under several typeIds prints only the lowest typeId's family; the others' series are counted as skipped.
    // A histogram family groups its bucket slots and its sum slots by base label (the bucket label without its
    // trailing le pair); a base prints its buckets cumulatively in key (bound) order, then _sum (scaled) and
    // _count, or, if it is not complete, nothing and one skipped (see renderHistogram).
    // Size both scratch spans to reader.maxSlots(): the only size that can never be short. Fewer than the live
    // slots gives scratchShort (nothing printed, overflow NOT set, liveSeen = how many were found); overflow means
    // only that the text buffer was too small.
    // Allocates nothing and never throws; std::sort works in place on the caller's spans.
    template <class Reader>
    [[nodiscard]] static RenderResult renderNamed(const Reader& reader, NamedScratch scratch, std::span<char> out,
                                                  NamedOptions opts = {}) noexcept {
        Sink s{out.data(), out.size(), 0, false};
        const size_t cap = std::min(scratch.live.size(), scratch.order.size());
        size_t n = 0;
        uint32_t liveSeen = 0;
        reader.forEachLive([&](const Live& l) {
            ++liveSeen;  // keeps counting past the capacity, copying nothing
            if (n >= cap) return;
            scratch.live[n] = l;
            scratch.order[n] = static_cast<int32_t>(n);
            ++n;
        });
        if (liveSeen > cap) {
            RenderResult shortScratch{0, false, 0, true};
            shortScratch.liveSeen = liveSeen;
            return shortScratch;
        }

        const std::span<Live> live = scratch.live;
        const std::span<int32_t> order = scratch.order.first(n);
        std::sort(order.begin(), order.end(), [&](int32_t a, int32_t b) noexcept {
            const Live& x = live[static_cast<size_t>(a)];
            const Live& y = live[static_cast<size_t>(b)];
            if (x.typeId != y.typeId) return x.typeId < y.typeId;
            if (const int c = x.label().compare(y.label()); c != 0) return c < 0;
            const auto kx = x.key();
            const auto ky = y.key();
            return std::lexicographical_compare(kx.begin(), kx.end(), ky.begin(), ky.end());
        });
        const auto at = [&](size_t i) -> const Live& { return live[static_cast<size_t>(order[i])]; };

        // The descriptors are contiguous after the sort.
        size_t dBegin = 0;
        while (dBegin < n && at(dBegin).typeId < kFamilyDescriptorType) ++dBegin;
        size_t dEnd = dBegin;
        while (dEnd < n && at(dEnd).typeId == kFamilyDescriptorType) ++dEnd;

        // Descriptors of separate publishFamilies calls can name one typeId. Sorted by (family typeId, regId), the
        // first decodable one of a typeId is the one used and the rest are ignored; renderNamed has no other
        // way to pick one that does not depend on the order the slots were scanned in.
        const auto familyTypeOf = [&](const Live& d) noexcept -> int64_t {
            if (d.keyLength != 4) return INT64_MIN;  // never decodes
            int32_t id;
            std::memcpy(&id, d.keyBytes.data(), 4);
            return id;
        };
        std::sort(order.begin() + static_cast<std::ptrdiff_t>(dBegin), order.begin() + static_cast<std::ptrdiff_t>(dEnd),
                  [&](int32_t a, int32_t b) noexcept {
                      const Live& x = live[static_cast<size_t>(a)];
                      const Live& y = live[static_cast<size_t>(b)];
                      const int64_t kx = familyTypeOf(x);
                      const int64_t ky = familyTypeOf(y);
                      return kx != ky ? kx < ky : x.regId < y.regId;
                  });
        constexpr size_t kNoDescriptor = static_cast<size_t>(-1);
        // The index of the descriptor used for family typeId `typeId` (decoded into f), or kNoDescriptor.
        const auto resolve = [&](int32_t typeId, FamilyView& f) noexcept {
            size_t lo = dBegin, hi = dEnd;
            while (lo < hi) {
                const size_t mid = lo + (hi - lo) / 2;
                if (familyTypeOf(at(mid)) < typeId) lo = mid + 1; else hi = mid;
            }
            for (size_t i = lo; i < dEnd && familyTypeOf(at(i)) == typeId; ++i) {
                if (decodeFamily(at(i), f)) return i;
            }
            return kNoDescriptor;
        };
        const auto hasSlots = [&](int32_t typeId) noexcept {
            const auto lo = std::partition_point(order.begin(), order.end(), [&](int32_t i) noexcept {
                return live[static_cast<size_t>(i)].typeId < typeId;
            });
            return lo != order.end() && live[static_cast<size_t>(*lo)].typeId == typeId;
        };
        enum class Role { Named, HistogramSum, None };
        // `sumHasBuckets`: for a HistogramSum, whether a histogram family using this type as its sum has slots.
        // The histogram family that owns the sum slots of `sumTypeId`: 0 = none, -1 = contested (several used
        // histogram descriptors name it, published by separate calls). A sum slot carries no histogram typeId, so a
        // contested sum type cannot be split: every contender is blocked below and its bases are skipped.
        // `anyBuckets`: whether some histogram naming it has bucket slots.
        const auto sumOwnerOf = [&](int32_t sumTypeId, bool* anyBuckets = nullptr) noexcept {
            int32_t owner = 0;
            for (size_t i = dBegin; i < dEnd; ++i) {
                FamilyView g, used;
                if (decodeFamily(at(i), g) && g.type == FamilyType::Histogram && g.sumTypeId == sumTypeId &&
                    resolve(g.typeId, used) == i) {
                    if (anyBuckets != nullptr && hasSlots(g.typeId)) *anyBuckets = true;
                    owner = owner == 0 ? g.typeId : -1;
                }
            }
            return owner;
        };
        const auto describe = [&](int32_t typeId, FamilyView& f, bool* sumHasBuckets = nullptr) noexcept {
            if (resolve(typeId, f) != kNoDescriptor) return Role::Named;
            bool anyBuckets = false;
            if (sumOwnerOf(typeId, &anyBuckets) != 0) {
                if (sumHasBuckets != nullptr) *sumHasBuckets = anyBuckets;
                return Role::HistogramSum;
            }
            return Role::None;
        };

        uint32_t skipped = 0;
        uint32_t undescribed = 0;
        for (size_t g = 0; g < n;) {
            const int32_t typeId = at(g).typeId;
            size_t gEnd = g;
            while (gEnd < n && at(gEnd).typeId == typeId) ++gEnd;
            FamilyView f;
            bool sumHasBuckets = true;
            const Role role = typeId != kFamilyDescriptorType ? describe(typeId, f, &sumHasBuckets) : Role::None;
            if (role == Role::HistogramSum && !sumHasBuckets) {
                // No bucket slot of the family exists, so renderHistogram never runs: these sums are orphans.
                for (size_t i = g; i < gEnd;) {
                    size_t j = i + 1;
                    while (j < gEnd && at(j).label() == at(i).label() && sameKey(at(i), at(j))) ++j;
                    ++skipped;
                    i = j;
                }
            }
            if (role == Role::None && typeId != kFamilyDescriptorType && !opts.genericUndescribed) {
                undescribed += static_cast<uint32_t>(gEnd - g);
            }
            if (role == Role::Named) {
                // Another descriptor with the same name and a lower typeId owns the name.
                bool emit = true;
                for (size_t i = dBegin; i < dEnd && emit; ++i) {
                    FamilyView o, used;
                    if (decodeFamily(at(i), o) && o.typeId < f.typeId && o.name == f.name &&
                        resolve(o.typeId, used) == i) {
                        emit = false;
                    }
                }
                // A histogram whose sum type is some family's own type loses to that family, and histograms sharing
                // a sum type all lose (see sumOwnerOf): they print nothing and their bases are skipped.
                FamilyView sumOwner;
                const bool blocked = f.type == FamilyType::Histogram &&
                                     (resolve(f.sumTypeId, sumOwner) != kNoDescriptor || sumOwnerOf(f.sumTypeId) != f.typeId);
                emit = emit && !blocked;
                if (emit) {
                    if (!f.help.empty()) {
                        s.put("# HELP ");
                        s.put(f.name);
                        s.putChar(' ');
                        s.putHelp(f.help);
                        s.putChar('\n');
                    }
                    s.put("# TYPE ");
                    s.put(f.name);
                    s.put(f.type == FamilyType::Counter ? " counter\n"
                          : f.type == FamilyType::Gauge ? " gauge\n"
                                                        : " histogram\n");
                }
                if (f.type == FamilyType::Histogram) {
                    renderHistogram(s, f, order, live, g, gEnd, emit, !blocked, skipped);
                    g = gEnd;
                    continue;
                }
                const bool byLabel = f.labels == LabelMode::Set;
                for (size_t i = g; i < gEnd;) {
                    size_t j = i + 1;
                    while (j < gEnd && (!byLabel || at(j).label() == at(i).label())) ++j;
                    int64_t v = at(i).value;
                    for (size_t k = i + 1; k < j; ++k) {
                        const int64_t x = at(k).value;
                        if (f.type == FamilyType::Gauge && f.merge == Merge::Max) {
                            v = std::max(v, x);
                        } else {
                            v = static_cast<int64_t>(static_cast<uint64_t>(v) + static_cast<uint64_t>(x));
                        }
                    }
                    const std::string_view label = byLabel ? at(i).label() : std::string_view{};
                    if (!emit || !isValidLabelSet(label, false)) {
                        ++skipped;
                    } else {
                        s.put(f.name);
                        if (!label.empty()) {
                            s.putChar('{');
                            s.put(label);
                            s.putChar('}');
                        }
                        s.putChar(' ');
                        if (f.scaleExp == 0) {
                            s.putNumber(v);
                        } else {
                            char num[48];
                            s.put(std::string_view(num, formatScaled(v, f.scaleExp, std::span<char>(num))));
                        }
                        s.putChar('\n');
                    }
                    i = j;
                }
            }
            g = gEnd;
        }

        // Slots of no family, in the 2.0 generic form: counters, then gauges (only on request).
        for (const MetricKind kind : {MetricKind::Counter, MetricKind::Gauge}) {
            if (!opts.genericUndescribed) break;
            bool head = false;
            for (size_t g = 0; g < n;) {
                const int32_t typeId = at(g).typeId;
                size_t gEnd = g;
                while (gEnd < n && at(gEnd).typeId == typeId) ++gEnd;
                FamilyView f;
                if (typeId != kFamilyDescriptorType && describe(typeId, f) == Role::None) {
                    for (size_t i = g; i < gEnd; ++i) {
                        const Live& l = at(i);
                        if (l.kind != kind) continue;
                        const bool counter = kind == MetricKind::Counter;
                        if (!head) {
                            head = true;
                            s.put(counter ? "# HELP metrics_counter Monotonic total of a slot, by type id, registration id and label.\n"
                                            "# TYPE metrics_counter counter\n"
                                          : "# HELP metrics_gauge Level of a slot, by type id, registration id and label.\n"
                                            "# TYPE metrics_gauge gauge\n");
                        }
                        series(s, counter ? "metrics_counter" : "metrics_gauge", l);
                        s.putNumber(l.value);
                        s.putChar('\n');
                    }
                }
                g = gEnd;
            }
        }
        RenderResult result{s.len, s.overflow, skipped, false};
        result.undescribed = undescribed;
        result.liveSeen = liveSeen;
        return result;
    }

private:
    struct Sink {
        char* dst;
        size_t cap;
        size_t len;
        bool overflow;
        void put(std::string_view v) noexcept {
            if (overflow) return;
            if (len + v.size() > cap) { overflow = true; return; }  // nothing of v is written
            if (!v.empty()) std::memcpy(dst + len, v.data(), v.size());
            len += v.size();
        }
        void putChar(char c) noexcept { put(std::string_view(&c, 1)); }
        template <class T>
        void putNumber(T v) noexcept {
            char tmp[40];
            const auto r = std::to_chars(tmp, tmp + sizeof tmp, v);
            put(std::string_view(tmp, static_cast<size_t>(r.ptr - tmp)));
        }
        // # HELP text: backslash and newline are escaped (the newline cannot occur in a published help).
        void putHelp(std::string_view v) noexcept {
            size_t run = 0;
            for (size_t i = 0; i < v.size(); ++i) {
                const char c = v[i];
                const char* esc = c == '\\' ? "\\\\" : c == '\n' ? "\\n" : nullptr;
                if (esc == nullptr) continue;
                put(v.substr(run, i - run));
                put(esc);
                run = i + 1;
            }
            put(v.substr(run));
        }
        // Runs of characters that need no escape are written with one put each, not one per character.
        void putEscaped(std::string_view v) noexcept {
            size_t run = 0;
            for (size_t i = 0; i < v.size(); ++i) {
                const char c = v[i];
                const char* esc = c == '\\' ? "\\\\" : c == '"' ? "\\\"" : c == '\n' ? "\\n" : nullptr;
                if (esc == nullptr) continue;
                put(v.substr(run, i - run));
                put(esc);
                run = i + 1;
            }
            put(v.substr(run));
        }
    };

    // Splits a bucket slot label into its base and its trailing le="..." pair. False if it has none.
    [[nodiscard]] static bool bucketParts(std::string_view l, std::string_view& base, std::string_view& le) noexcept {
        const size_t p = l.rfind("le=\"");
        if (p == std::string_view::npos || l.back() != '"') return false;
        if (p != 0 && l[p - 1] != ',') return false;
        base = p == 0 ? std::string_view{} : l.substr(0, p - 1);
        le = l.substr(p);
        return true;
    }
    static bool sameKey(const Live& a, const Live& b) noexcept {
        const auto x = a.key();
        const auto y = b.key();
        return std::equal(x.begin(), x.end(), y.begin(), y.end());
    }

    // Prints the histogram family `f`: its bucket slots are order[g, gEnd), its sum slots those of sumTypeId.
    // The bucket slots hold per-range counts (see Histogram.h); they are made cumulative here, from this one scan,
    // so the printed buckets never decrease and +Inf is _count by construction.
    // Per base label (the bucket label without its trailing le pair), the writers' slots are merged by key index.
    // A base prints only if it is complete: key indexes 0..m, one byte each, every writer's slot at one index
    // carrying the same le text, +Inf at index m and nowhere else, a valid base label, and a sum slot. Any other
    // base prints nothing and is counted as ONE skipped, whatever the number of its slots. With emit false (a
    // duplicate family name) every base is skipped that way; with useSums false the sum slots are not this
    // family's to consume (their type is another family's). A sum with no bucket base is an orphan, counted.
    static void renderHistogram(Sink& s, const FamilyView& f, std::span<int32_t> order, std::span<const Live> live,
                                size_t g, size_t gEnd, bool emit, bool useSums, uint32_t& skipped) noexcept {
        const auto at = [&](size_t i) -> const Live& { return live[static_cast<size_t>(order[i])]; };
        const auto baseOf = [&](const Live& l) noexcept {
            std::string_view b, le;
            return bucketParts(l.label(), b, le) ? b : l.label();
        };
        std::sort(order.begin() + static_cast<std::ptrdiff_t>(g), order.begin() + static_cast<std::ptrdiff_t>(gEnd),
                  [&](int32_t a, int32_t b) noexcept {
                      const Live& x = live[static_cast<size_t>(a)];
                      const Live& y = live[static_cast<size_t>(b)];
                      if (const int c = baseOf(x).compare(baseOf(y)); c != 0) return c < 0;
                      const auto kx = x.key();
                      const auto ky = y.key();
                      if (std::lexicographical_compare(kx.begin(), kx.end(), ky.begin(), ky.end())) return true;
                      if (std::lexicographical_compare(ky.begin(), ky.end(), kx.begin(), kx.end())) return false;
                      return x.label().compare(y.label()) < 0;  // same key: equal le texts end up adjacent
                  });
        // The sum slots, sorted by (label, key) like everything else.
        size_t sBegin = 0, sEnd = 0;
        if (useSums) {
            const auto lo = std::partition_point(order.begin(), order.end(), [&](int32_t i) noexcept {
                return live[static_cast<size_t>(i)].typeId < f.sumTypeId;
            });
            const auto hi = std::partition_point(lo, order.end(), [&](int32_t i) noexcept {
                return live[static_cast<size_t>(i)].typeId == f.sumTypeId;
            });
            sBegin = static_cast<size_t>(lo - order.begin());
            sEnd = static_cast<size_t>(hi - order.begin());
        }
        size_t sPos = sBegin;
        // Passes over the sum slots while `orphan` holds, counting each merged series (by key) as skipped.
        const auto skipSums = [&](auto orphan) noexcept {
            while (sPos < sEnd && orphan(at(sPos))) {
                size_t e = sPos + 1;
                while (e < sEnd && at(e).label() == at(sPos).label() && sameKey(at(sPos), at(e))) ++e;
                ++skipped;
                sPos = e;
            }
        };

        // Walks the bucket slots order[i, j) of `base` by key index. False if the base is not complete; with
        // print true it also writes the cumulative bucket lines (only called once the base is known complete).
        // `total` ends as the running count after the last index.
        const auto walk = [&](size_t i, size_t j, std::string_view base, bool print, int64_t& total) noexcept {
            if (!isValidLabelSet(base, true)) return false;
            uint64_t running = 0;
            size_t index = 0;
            size_t infs = 0;
            bool lastIsInf = false;
            for (size_t a = i; a < j;) {
                size_t b = a + 1;
                uint64_t v = static_cast<uint64_t>(at(a).value);
                while (b < j && sameKey(at(a), at(b))) {
                    v += static_cast<uint64_t>(at(b).value);
                    ++b;
                }
                const auto key = at(a).key();
                if (key.size() != 1 || static_cast<size_t>(key[0]) != index) return false;
                const std::string_view label = at(a).label();
                if (label != at(b - 1).label()) return false;  // writers disagree on this bucket's le
                std::string_view bb, le;
                if (!bucketParts(label, bb, le) || !isValidLabelSet(label, false)) return false;
                lastIsInf = le == "le=\"+Inf\"";
                infs += lastIsInf ? 1 : 0;
                running += v;
                if (print) {
                    s.put(f.name);
                    s.put("_bucket{");
                    s.put(label);
                    s.put("} ");
                    s.putNumber(static_cast<int64_t>(running));
                    s.putChar('\n');
                }
                ++index;
                a = b;
            }
            total = static_cast<int64_t>(running);
            return index != 0 && infs == 1 && lastIsInf;
        };

        for (size_t i = g; i < gEnd;) {
            const std::string_view base = baseOf(at(i));
            size_t j = i;
            while (j < gEnd && baseOf(at(j)) == base) ++j;
            skipSums([&](const Live& l) noexcept { return l.label().compare(base) < 0; });  // orphan sums
            int64_t sum = 0;
            bool haveSum = false;
            while (sPos < sEnd && at(sPos).label() == base) {
                sum = static_cast<int64_t>(static_cast<uint64_t>(sum) + static_cast<uint64_t>(at(sPos).value));
                haveSum = true;
                ++sPos;
            }
            int64_t count = 0;
            if (emit && haveSum && walk(i, j, base, false, count)) {
                (void)walk(i, j, base, true, count);
                for (const bool isSum : {true, false}) {
                    s.put(f.name);
                    s.put(isSum ? "_sum" : "_count");
                    if (!base.empty()) {
                        s.putChar('{');
                        s.put(base);
                        s.putChar('}');
                    }
                    s.putChar(' ');
                    if (isSum) {
                        char num[48];
                        s.put(std::string_view(num, formatScaled(sum, f.scaleExp, std::span<char>(num))));
                    } else {
                        s.putNumber(count);
                    }
                    s.putChar('\n');
                }
            } else {
                ++skipped;
            }
            i = j;
        }
        skipSums([](const Live&) noexcept { return true; });  // sums sorting after the last base are orphans too
    }

    static void series(Sink& s, std::string_view family, const Live& l) noexcept {
        s.put(family);
        s.put("{type=\"");
        s.putNumber(l.typeId);
        s.put("\",reg_id=\"");
        s.putNumber(l.regId);
        s.put("\",label=\"");
        s.putEscaped(l.label());
        s.put("\"} ");
    }
};

}  // namespace metrics
