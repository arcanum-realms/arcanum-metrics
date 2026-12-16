// Writer / allocator / reader stress. Run under TSan: every cross-thread word goes through std::atomic_ref.
//
// Threads (the library starts none; the test owns them):
//  - 4 writer threads, each owns 8 slots and adds 1 to each, kWriterIterations times;
//  - the allocator thread (owner of MetricsWriter) frees and reallocates one block of 8 slots kBlockCycles times,
//    each cycle under a new owner tag, writing tag * 1e9 + k into the block's slots;
//  - a reader thread scans continuously until the "done" slot, written by the main thread, reads 1; the main
//    thread stores "joined" first, and the reader then has a bounded number of scans to see "done".
// The reader never reads key or label bytes: those are plain bytes by design and are only valid until reuse.
#include "TestDir.h"
#include "TestHelpers.h"

#include "metrics/Families.h"
#include "metrics/Histogram.h"
#include "metrics/Labels.h"
#include "metrics/MetricsFile.h"
#include "metrics/MetricsReader.h"
#include "metrics/MetricsWriter.h"
#include "metrics/PrometheusText.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace metrics;

namespace {
constexpr int kWriters = 4;
constexpr int kSlotsPerWriter = 8;
constexpr int64_t kWriterIterations = 1'000'000;
constexpr int kBlockSlots = 8;
constexpr int kBlockCycles = 10'000;
constexpr int kUpdatesPerCycle = 3;
constexpr int64_t kRegIdScale = 1'000'000'000;
constexpr int64_t kFirstBlockRegId = 1000;
constexpr int kBlockFirstSlot = kWriters * kSlotsPerWriter;
constexpr int kJoinedSlot = kBlockFirstSlot + kBlockSlots;  // main: writers and allocator have been joined
constexpr int kDoneSlot = kJoinedSlot + 1;                  // main: stored right after "joined"
constexpr int kTotalSlots = kDoneSlot + 1;
constexpr uint64_t kSeed = 0x5EEDC0DEULL;
// Hard caps: a stuck run fails in seconds instead of hanging. A normal run needs about 25 thousand scans before
// "joined" (the writers take seconds); once "joined" is visible, "done" must follow within kScansAfterJoined.
constexpr int64_t kMaxScansBeforeJoined = 400'000;  // about 16x the scans of a normal TSan run
constexpr int64_t kScansAfterJoined = 10'000;

struct ReaderResult {
    int64_t scans = 0;
    int64_t violations = 0;
    int64_t blockTagsSeen = 0;
    int64_t reusedSeen = 0;
    bool timedOut = false;     // never saw "joined" within the cap
    bool missedDone = false;   // saw "joined" but not "done" within kScansAfterJoined scans
};

void readerLoop(const MetricsFile& file, ReaderResult& out) {
    MetricsReader reader(file);
    struct Last { int64_t regId = -1; int64_t value = 0; };
    std::array<Last, kTotalSlots> last{};
    int64_t lastBlockTag = -1;
    int64_t scansSinceJoined = -1;  // -1: not joined yet
    for (int64_t scan = 0;; ++scan) {
        if (scansSinceJoined < 0 && scan >= kMaxScansBeforeJoined) { out.timedOut = true; return; }
        if (scansSinceJoined >= kScansAfterJoined) { out.missedDone = true; return; }
        if (scansSinceJoined >= 0) ++scansSinceJoined;
        ++out.scans;
        bool done = false;
        for (int32_t s = 0; s < kTotalSlots; ++s) {
            const SlotView v = reader.read(s);
            if (std::holds_alternative<Reused>(v)) { ++out.reusedSeen; continue; }
            const Live* l = std::get_if<Live>(&v);
            if (l == nullptr) continue;
            Last& lv = last[static_cast<size_t>(s)];
            if (lv.regId == l->regId && l->value < lv.value) ++out.violations;  // monotonic per regId
            lv.regId = l->regId;
            lv.value = l->value;
            if (s < kBlockFirstSlot) {
                if (l->value < 0 || l->value > kWriterIterations) ++out.violations;
            } else if (s < kJoinedSlot) {
                // the block writes ownerTag * 1e9 + k; 0 is the zeroed value before its first update
                if (l->value != 0 && (l->value / kRegIdScale != l->ownerTag ||
                                      l->value % kRegIdScale > kUpdatesPerCycle)) {
                    ++out.violations;
                }
                if (l->ownerTag != lastBlockTag) { ++out.blockTagsSeen; lastBlockTag = l->ownerTag; }
            } else if (s == kJoinedSlot) {
                if (l->value == 1 && scansSinceJoined < 0) scansSinceJoined = 0;
            } else if (l->value == 1) {
                done = true;
            }
        }
        if (done) return;
    }
}
}  // namespace

TEST(MetricsConcurrencyRegression, WriterReaderAllocatorUnderTsanRegression) {
    metrics::testing::TestDir dir;
    const std::string path = dir.path("c.dat");
    MetricsFile file;
    CreateParams cp{path.c_str(), kTotalSlots, kTotalSlots, 1, 1, {}};
    ASSERT_EQ(MetricsFile::create(cp, file), FileStatus::Ok);
    std::vector<int32_t> stack(kTotalSlots + 1);
    MetricsWriter alloc = metrics::testing::makeWriter(file, stack);

    // Allocation order fixes the slot numbers: writer slots 0..31, block 32..39, done 40. The block is
    // allocated by the allocator thread below; here the writer slots and "done" are allocated, then the block
    // is allocated and freed once so its slots exist at the right numbers.
    std::array<std::array<SlotWriter, kSlotsPerWriter>, kWriters> mine;
    for (int w = 0; w < kWriters; ++w) {
        for (int i = 0; i < kSlotsPerWriter; ++i) {
            const AllocResult r = alloc.allocate(10 + w, MetricKind::Counter, -1, {}, "w");
            ASSERT_EQ(r.status, AllocStatus::Ok);
            mine[static_cast<size_t>(w)][static_cast<size_t>(i)] = r.writer;
        }
    }
    std::array<SlotWriter, kBlockSlots> block0;
    for (int i = 0; i < kBlockSlots; ++i) {
        const AllocResult r = alloc.allocate(20, MetricKind::Gauge, kFirstBlockRegId - 1, {}, "b");  // owner tag
        ASSERT_EQ(r.status, AllocStatus::Ok);
        block0[static_cast<size_t>(i)] = r.writer;
    }
    const AllocResult joinedR = alloc.allocate(31, MetricKind::Gauge, -1, {}, "joined");
    ASSERT_EQ(joinedR.writer.slot(), kJoinedSlot);
    const AllocResult doneR = alloc.allocate(30, MetricKind::Gauge, -1, {}, "done");
    ASSERT_EQ(doneR.status, AllocStatus::Ok);
    ASSERT_EQ(doneR.writer.slot(), kDoneSlot);
    for (const SlotWriter& b : block0) ASSERT_EQ(alloc.free(b.slot()), FreeStatus::Ok);

    ReaderResult result;
    std::thread reader([&] { readerLoop(file, result); });

    std::vector<std::thread> writers;
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w] {
            std::mt19937_64 rng(kSeed + static_cast<uint64_t>(w));
            const size_t rot = static_cast<size_t>(rng() % kSlotsPerWriter);  // seeded start of the slot rotation
            auto& slots = mine[static_cast<size_t>(w)];
            for (int64_t it = 0; it < kWriterIterations; ++it) {
                for (size_t k = 0; k < kSlotsPerWriter; ++k) slots[(k + rot) % kSlotsPerWriter].add(1);
            }
        });
    }
    std::thread allocator([&] {
        for (int cycle = 0; cycle < kBlockCycles; ++cycle) {
            const int64_t tag = kFirstBlockRegId + cycle;  // shared by the block; each slot still gets its own regId
            std::array<SlotWriter, kBlockSlots> b;
            for (int i = 0; i < kBlockSlots; ++i) {
                const AllocResult r = alloc.allocate(20, MetricKind::Gauge, tag, {}, "b");
                if (r.status != AllocStatus::Ok) { ADD_FAILURE() << "block allocate failed"; return; }
                b[static_cast<size_t>(i)] = r.writer;
            }
            for (int k = 1; k <= kUpdatesPerCycle; ++k) {
                for (const SlotWriter& s : b) s.set(tag * kRegIdScale + k);
            }
            for (const SlotWriter& s : b) {
                if (alloc.free(s.slot()) != FreeStatus::Ok) { ADD_FAILURE() << "block free failed"; return; }
            }
        }
    });

    for (std::thread& t : writers) t.join();
    allocator.join();
    joinedR.writer.set(1);  // main is the single writer of both slots
    doneR.writer.set(1);
    reader.join();

    RecordProperty("reader_scans", std::to_string(result.scans));
    EXPECT_FALSE(result.timedOut) << "the reader never saw 'joined' in " << result.scans << " scans";
    EXPECT_FALSE(result.missedDone) << "'done' was not visible " << kScansAfterJoined << " scans after 'joined'";
    EXPECT_EQ(result.violations, 0);
    EXPECT_GT(result.scans, 0);
    EXPECT_GT(result.blockTagsSeen, 0) << "the reader never overlapped the allocator: vacuous run";
    MetricsReader check(file);
    for (int s = 0; s < kBlockFirstSlot; ++s) {
        const SlotView v = check.read(s);
        ASSERT_TRUE(std::holds_alternative<Live>(v)) << "slot " << s;
        EXPECT_EQ(std::get<Live>(v).value, kWriterIterations) << "slot " << s;
    }
}

namespace {
// The values N of the lines `<prefix>...} N`, in order (prefix includes the opening brace).
std::vector<long> valuesOf(const std::string& text, const std::string& prefix) {
    std::vector<long> out;
    for (size_t p = text.find(prefix); p != std::string::npos; p = text.find(prefix, p + 1)) {
        if (p != 0 && text[p - 1] != '\n') continue;
        const size_t close = text.find("} ", p);
        if (close != std::string::npos) out.push_back(std::strtol(text.c_str() + close + 2, nullptr, 10));
    }
    return out;
}
}  // namespace

// A writer thread observes into a histogram while the allocator thread churns a per-namespace counter series
// (allocate, add, free, reallocate), and the test thread renders. Every rendering must be internally consistent:
// buckets never decrease and +Inf equals _count, which per-range bucket slots guarantee even when a scan
// straddles an observe.
TEST(MetricsConcurrencyRegression, RenderNamedUnderObserveAndFamilyChurnRegression) {
    metrics::testing::TestDir dir;
    const std::string path = dir.path("named.dat");
    MetricsFile file;
    constexpr int32_t kSlots = 64;
    CreateParams cp{path.c_str(), kSlots, kSlots, 1, 1, {}};
    ASSERT_EQ(MetricsFile::create(cp, file), FileStatus::Ok);
    std::vector<int32_t> stack(kSlots + 1);
    MetricsWriter alloc = metrics::testing::makeWriter(file, stack);

    const Family rows[] = {{5, "lat_seconds", "Latency.", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 505, 0},
                           {7, "rune_ns_bytes_total", "Bytes.", FamilyType::Counter}};
    ASSERT_EQ(publishFamilies(alloc, rows), FamilyStatus::Ok);
    const int64_t bounds[] = {10, 20, 30, 40};
    HistogramWriter hist;
    ASSERT_EQ(allocateHistogram(alloc, 5, 505, "lane=\"0\"", bounds, 0, hist), HistogramStatus::Ok);

    std::atomic<bool> stop{false};
    int64_t observed = 0;  // owned by the writer thread until it is joined
    std::thread writer([&] {
        int64_t i = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            hist.observe(i++ % 50);
            ++observed;
        }
    });
    std::atomic<int64_t> cycles{0};
    std::thread allocator([&] {  // from here on `alloc` belongs to this thread
        int64_t k = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            LabelSet ls;
            const char id[2] = {static_cast<char>('0' + k % 7), '\0'};
            if (!ls.add("ns", k % 2 != 0 ? "a" : "bb") || !ls.add("ns_id", id)) { ADD_FAILURE() << "label"; return; }
            const AllocResult r = alloc.allocate(7, MetricKind::Counter, k % 7, {}, ls.view());
            if (r.status != AllocStatus::Ok) { ADD_FAILURE() << "allocate failed"; return; }
            r.writer.add(1);
            if (alloc.free(r.writer.slot()) != FreeStatus::Ok) { ADD_FAILURE() << "free failed"; return; }
            ++k;
            cycles.store(k, std::memory_order_relaxed);
        }
    });

    std::vector<Live> live(kSlots);
    std::vector<int32_t> order(kSlots);
    std::vector<char> buf(1 << 16);
    MetricsReader reader(file);
    constexpr int kMinRenders = 3000;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    int renders = 0, withChurn = 0, bad = 0;
    for (; renders < kMinRenders || (withChurn == 0 && std::chrono::steady_clock::now() < deadline); ++renders) {
        const RenderResult rr = PrometheusText::renderNamed(reader, NamedScratch{live, order}, std::span<char>(buf));
        ASSERT_FALSE(rr.overflow);
        ASSERT_FALSE(rr.scratchShort);
        EXPECT_EQ(rr.skipped, 0u);
        EXPECT_EQ(rr.undescribed, 0u);
        const std::string t(buf.data(), rr.length);
        if (t.find("rune_ns_bytes_total{ns=") != std::string::npos) ++withChurn;
        const std::vector<long> buckets = valuesOf(t, "lat_seconds_bucket{");
        const std::vector<long> count = valuesOf(t, "lat_seconds_count{");
        if (buckets.size() != 5 || count.size() != 1 || buckets.back() != count[0] ||
            !std::is_sorted(buckets.begin(), buckets.end())) {
            if (++bad == 1) ADD_FAILURE() << "inconsistent rendering:\n" << t;
        }
    }
    stop.store(true, std::memory_order_relaxed);
    writer.join();
    allocator.join();
    RecordProperty("renders", std::to_string(renders));
    RecordProperty("observed", std::to_string(observed));
    EXPECT_EQ(bad, 0);
    EXPECT_GT(observed, 0);
    EXPECT_GT(cycles.load(), 0);
    EXPECT_GT(withChurn, 0) << "the renders never saw the churning series: vacuous run";

    // Quiescent: every observation is in exactly one bucket and in the count.
    const RenderResult rr = PrometheusText::renderNamed(reader, NamedScratch{live, order}, std::span<char>(buf));
    const std::string t(buf.data(), rr.length);
    EXPECT_EQ(valuesOf(t, "lat_seconds_count{"), std::vector<long>{static_cast<long>(observed)});
    EXPECT_EQ(valuesOf(t, "lat_seconds_bucket{").back(), static_cast<long>(observed));
}
