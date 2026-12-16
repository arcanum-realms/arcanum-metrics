#include "AllocCounter.h"
#include "TestDir.h"
#include "TestHelpers.h"

#include "metrics/Families.h"
#include "metrics/Histogram.h"
#include "metrics/Labels.h"
#include "metrics/MetricsFile.h"
#include "metrics/MetricsReader.h"
#include "metrics/MetricsWriter.h"
#include "metrics/PrometheusText.h"
#ifdef __linux__  // SystemMetrics.h reads /proc through getdents64
#include "metrics/SystemMetrics.h"
#endif

#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace metrics;

namespace {
struct Env {
    metrics::testing::TestDir dir;
    MetricsFile file;
    std::vector<int32_t> stack;
    MetricsWriter w;
    std::vector<Live> live;
    std::vector<int32_t> order;
    std::vector<char> buf;
    explicit Env(int32_t n, size_t scratch = 64) : stack(static_cast<size_t>(n) + 1), live(scratch), order(scratch), buf(1 << 16) {
        const std::string p = dir.path("n.dat");
        CreateParams cp{p.c_str(), n, n, 1, 1, {}};
        EXPECT_EQ(MetricsFile::create(cp, file), FileStatus::Ok);
        w = metrics::testing::makeWriter(file, stack);
    }
    void publish(const Family& f) { ASSERT_EQ(publishFamilies(w, std::span<const Family>(&f, 1)), FamilyStatus::Ok); }
    SlotWriter slot(int32_t typeId, MetricKind kind, std::string_view label, int32_t keyByte = 0) {
        const std::byte key[1] = {static_cast<std::byte>(keyByte)};
        const AllocResult r = w.allocate(typeId, kind, -1, key, label);
        EXPECT_EQ(r.status, AllocStatus::Ok);
        return r.writer;
    }
    RenderResult render(size_t outSize = 1 << 16, NamedOptions opts = {}) {
        MetricsReader r(file);
        return PrometheusText::renderNamed(r, NamedScratch{live, order}, std::span<char>(buf.data(), outSize), opts);
    }
    std::string text(const RenderResult& rr) const { return std::string(buf.data(), rr.length); }
};
}  // namespace

TEST(PrometheusNamed, CounterSlotsSumIntoOneSeries) {
    Env env(16);
    env.publish({7, "a_total", "A things.", FamilyType::Counter});
    env.slot(7, MetricKind::Counter, "x=\"1\"").add(3);
    env.slot(7, MetricKind::Counter, "x=\"1\"").add(4);
    env.slot(7, MetricKind::Counter, "x=\"2\"").add(5);
    const RenderResult rr = env.render();
    EXPECT_FALSE(rr.overflow);
    EXPECT_EQ(rr.skipped, 0u);
    EXPECT_EQ(env.text(rr),
              "# HELP a_total A things.\n# TYPE a_total counter\na_total{x=\"1\"} 7\na_total{x=\"2\"} 5\n");
}

TEST(PrometheusNamed, GaugeMergeMax) {
    Env env(16);
    env.publish({8, "b_age_seconds", "Age.", FamilyType::Gauge, Merge::Max});
    env.slot(8, MetricKind::Gauge, "").set(3);
    env.slot(8, MetricKind::Gauge, "").set(9);
    const RenderResult rr = env.render();
    EXPECT_EQ(env.text(rr), "# HELP b_age_seconds Age.\n# TYPE b_age_seconds gauge\nb_age_seconds 9\n");
}

TEST(PrometheusNamed, GaugeMergeSum) {
    Env env(16);
    env.publish({8, "b_age_seconds", "Age.", FamilyType::Gauge, Merge::Sum});
    env.slot(8, MetricKind::Gauge, "").set(3);
    env.slot(8, MetricKind::Gauge, "").set(9);
    EXPECT_EQ(env.text(env.render()), "# HELP b_age_seconds Age.\n# TYPE b_age_seconds gauge\nb_age_seconds 12\n");
}

TEST(PrometheusNamed, EmptyHelpPrintsNoHelpLine) {
    Env env(16);
    env.publish({8, "b", "", FamilyType::Gauge});
    env.slot(8, MetricKind::Gauge, "").set(1);
    EXPECT_EQ(env.text(env.render()), "# TYPE b gauge\nb 1\n");
}

TEST(PrometheusNamed, FamiliesInTypeIdOrder) {
    Env env(16);
    env.publish({9, "nine_total", "Nine.", FamilyType::Counter});
    env.publish({7, "seven_total", "Seven.", FamilyType::Counter});
    env.slot(9, MetricKind::Counter, "").add(1);
    env.slot(7, MetricKind::Counter, "").add(2);
    EXPECT_EQ(env.text(env.render()),
              "# HELP seven_total Seven.\n# TYPE seven_total counter\nseven_total 2\n"
              "# HELP nine_total Nine.\n# TYPE nine_total counter\nnine_total 1\n");
}

TEST(PrometheusNamed, UndescribedSlotsPrintGeneric) {
    Env env(16);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    env.slot(7, MetricKind::Counter, "").add(1);
    SlotWriter c = env.slot(42, MetricKind::Counter, "x");
    c.add(6);
    MetricsReader r(env.file);
    int64_t regId = -1;
    r.forEachLive([&](const Live& l) { if (l.typeId == 42) regId = l.regId; });
    const RenderResult rr = env.render(1 << 16, NamedOptions{true});
    EXPECT_EQ(env.text(rr),
              "# HELP a_total A.\n# TYPE a_total counter\na_total 1\n"
              "# HELP metrics_counter Monotonic total of a slot, by type id, registration id and label.\n"
              "# TYPE metrics_counter counter\n"
              "metrics_counter{type=\"42\",reg_id=\"" + std::to_string(regId) + "\",label=\"x\"} 6\n");
    // The same line render() prints.
    const auto rates = metrics::testing::makeRates<16, 4>(r);
    std::vector<char> plain(1 << 16);
    const RenderResult p = PrometheusText::render(r, *rates, std::span<char>(plain));
    const std::string line = "metrics_counter{type=\"42\",reg_id=\"" + std::to_string(regId) + "\",label=\"x\"} 6\n";
    EXPECT_NE(std::string(plain.data(), p.length).find(line), std::string::npos);
}

TEST(PrometheusNamed, UndescribedGaugePrintsGeneric) {
    Env env(16);
    env.slot(5, MetricKind::Gauge, "g").set(-4);
    const std::string t = env.text(env.render(1 << 16, NamedOptions{true}));
    EXPECT_NE(t.find("# TYPE metrics_gauge gauge\nmetrics_gauge{type=\"5\""), std::string::npos);
    EXPECT_EQ(t.find("metrics_counter"), std::string::npos);
}

TEST(PrometheusNamed, DescriptorsAreNeverPrinted) {
    Env env(16);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    const RenderResult rr = env.render();
    EXPECT_EQ(env.text(rr).find("1000306"), std::string::npos);
    EXPECT_EQ(env.text(rr).find("metrics_"), std::string::npos);
}

TEST(PrometheusNamed, LabelModeNonePrintsNoLabel) {
    Env env(16);
    env.publish({3, "n_bytes", "N.", FamilyType::Gauge, Merge::Sum, LabelMode::None});
    env.slot(3, MetricKind::Gauge, "n_bytes").set(11);
    EXPECT_EQ(env.text(env.render()), "# HELP n_bytes N.\n# TYPE n_bytes gauge\nn_bytes 11\n");
}

namespace {
bool hasLine(const std::string& t, const std::string& line) {
    size_t p = 0;
    while (p < t.size()) {
        size_t e = t.find('\n', p);
        if (e == std::string::npos) e = t.size();
        if (t.compare(p, e - p, line) == 0 && e - p == line.size()) return true;
        p = e + 1;
    }
    return false;
}
bool hasNumberLine(const std::string& t, const std::string& name) {
    size_t p = 0;
    while (p < t.size()) {
        size_t e = t.find('\n', p);
        if (e == std::string::npos) e = t.size();
        const std::string l = t.substr(p, e - p);
        if (l.size() > name.size() + 1 && l.compare(0, name.size() + 1, name + " ") == 0 &&
            l.find_first_not_of("0123456789", name.size() + 1) == std::string::npos) {
            return true;
        }
        p = e + 1;
    }
    return false;
}
}  // namespace

// Portable: the SystemMetrics slots written by hand (label = the metric name), as SystemMetrics::init does.
TEST(PrometheusNamed, SystemMetricsFamiliesPrintWithoutLabel) {
    Env env(32);
    ASSERT_EQ(publishFamilies(env.w, kSystemMetricsFamilies), FamilyStatus::Ok);
    env.slot(1'000'302, MetricKind::Gauge, "process_threads").set(3);
    env.slot(1'000'305, MetricKind::Counter, "process_metrics_read_errors_total").add(2);
    const std::string t = env.text(env.render());
    EXPECT_TRUE(hasLine(t, "# TYPE process_threads gauge")) << t;
    EXPECT_TRUE(hasLine(t, "process_threads 3")) << t;
    EXPECT_TRUE(hasLine(t, "# TYPE process_metrics_read_errors_total counter")) << t;
    EXPECT_TRUE(hasLine(t, "process_metrics_read_errors_total 2")) << t;
    EXPECT_EQ(t.find("metrics_gauge"), std::string::npos);
}

#ifdef __linux__
namespace {
const std::byte kSysKey[1] = {std::byte{0}};
}  // namespace

TEST(PrometheusNamed, SystemMetricsNamed) {
    Env env(32);
    ASSERT_EQ(publishFamilies(env.w, kSystemMetricsFamilies), FamilyStatus::Ok);
    SystemMetrics sm;
    ASSERT_EQ(sm.init(env.w, SystemMetricsParams{1'000'000'000, "/proc/self"}, kSysKey), SystemMetrics::Status::Ok);
    EXPECT_EQ(sm.doWork(0), 1);
    const std::string t = env.text(env.render());
    EXPECT_NE(t.find("# TYPE process_threads gauge\n"), std::string::npos);
    EXPECT_TRUE(hasNumberLine(t, "process_threads")) << t;
}

TEST(PrometheusNamed, SystemMetricsNamedFakeProc) {
    Env env(32);
    const std::string root = env.dir.path("proc");
    std::filesystem::create_directories(root + "/fd");
    std::ofstream(root + "/statm") << "10 5 0 0 0 0 0\n";
    std::ofstream(root + "/status") << "Name:\tx\nThreads:\t3\n";
    std::ofstream(root + "/fd/a") << "";
    ASSERT_EQ(publishFamilies(env.w, kSystemMetricsFamilies), FamilyStatus::Ok);
    SystemMetrics sm;
    ASSERT_EQ(sm.init(env.w, SystemMetricsParams{1'000'000'000, root.c_str()}, kSysKey), SystemMetrics::Status::Ok);
    EXPECT_EQ(sm.doWork(0), 1);
    const std::string t = env.text(env.render());
    EXPECT_TRUE(hasLine(t, "process_threads 3")) << t;
    EXPECT_TRUE(hasLine(t, "process_metrics_read_errors_total 0")) << t;
    EXPECT_EQ(t.find("metrics_gauge"), std::string::npos);
}
#endif

TEST(PrometheusNamed, BadLabelSkipped) {
    Env env(16);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    env.slot(7, MetricKind::Counter, "x=\"1\"}").add(1);
    env.slot(7, MetricKind::Counter, "y=\"2\"").add(2);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.skipped, 1u);
    EXPECT_EQ(env.text(rr), "# HELP a_total A.\n# TYPE a_total counter\na_total{y=\"2\"} 2\n");
}

TEST(PrometheusNamed, FreedSlotNotPrinted) {
    Env env(16);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    SlotWriter a = env.slot(7, MetricKind::Counter, "x=\"1\"");
    a.add(1);
    SlotWriter b = env.slot(7, MetricKind::Counter, "x=\"2\"");
    b.add(2);
    ASSERT_EQ(env.w.free(a.slot()), FreeStatus::Ok);
    EXPECT_EQ(env.text(env.render()), "# HELP a_total A.\n# TYPE a_total counter\na_total{x=\"2\"} 2\n");
}

TEST(PrometheusNamed, ScratchShort) {
    Env env(16, 2);
    env.slot(1, MetricKind::Counter, "a");
    env.slot(1, MetricKind::Counter, "b");
    env.slot(1, MetricKind::Counter, "c");
    const RenderResult rr = env.render();
    EXPECT_TRUE(rr.scratchShort);
    EXPECT_FALSE(rr.overflow);  // overflow means only "the text buffer is too small"
    EXPECT_EQ(rr.length, 0u);
    // Exactly as many slots as scratch is fine.
    Env ok(16, 3);
    ok.slot(1, MetricKind::Counter, "a");
    ok.slot(1, MetricKind::Counter, "b");
    ok.slot(1, MetricKind::Counter, "c");
    const RenderResult r2 = ok.render();
    EXPECT_FALSE(r2.scratchShort);
    EXPECT_FALSE(r2.overflow);
    EXPECT_EQ(r2.liveSeen, 3u);
}

TEST(PrometheusNamed, ScratchShortReportsLiveSlotsSeenRegression) {
    Env env(16, 2);
    for (int i = 0; i < 5; ++i) env.slot(1, MetricKind::Counter, "x");
    const RenderResult rr = env.render();
    EXPECT_TRUE(rr.scratchShort);
    EXPECT_FALSE(rr.overflow);
    EXPECT_EQ(rr.length, 0u);
    EXPECT_EQ(rr.liveSeen, 5u);  // counted past the scratch capacity
    // Scratch sized to maxSlots can never be short.
    Env full(16, 16);
    for (int i = 0; i < 16; ++i) full.slot(1, MetricKind::Counter, "x");
    const RenderResult r2 = full.render();
    EXPECT_FALSE(r2.scratchShort);
    EXPECT_EQ(r2.liveSeen, 16u);
}

TEST(PrometheusNamed, BufferOverflow) {
    Env env(16);
    env.publish({7, "a_total", "A things that are long enough.", FamilyType::Counter});
    env.slot(7, MetricKind::Counter, "x=\"1\"").add(1);
    const RenderResult rr = env.render(16);
    EXPECT_TRUE(rr.overflow);
    EXPECT_LE(rr.length, 16u);
    EXPECT_FALSE(rr.scratchShort);
}

TEST(PrometheusNamed, NoAllocation) {
    Env env(128, 128);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    env.publish({8, "g_level", "G.", FamilyType::Gauge, Merge::Max});
    env.publish({5, "h_seconds", "H.", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 505, 3});
    for (int i = 0; i < 40; ++i) env.slot(7, MetricKind::Counter, "x=\"" + std::to_string(i % 25) + "\"").add(i);
    for (int i = 0; i < 10; ++i) env.slot(8, MetricKind::Gauge, "").set(i);
    env.slot(99, MetricKind::Counter, "u").add(1);
    HistogramWriter h;
    const int64_t bounds[] = {500, 1000, 5000};
    ASSERT_EQ(allocateHistogram(env.w, 5, 505, "lane=\"0\"", bounds, 3, h), HistogramStatus::Ok);
    for (int64_t v = 0; v < 8000; v += 250) h.observe(v);
    MetricsReader r(env.file);
    RenderResult rr{};
    int64_t renderAllocs = -1;
    {
        metrics::testing::AllocScope scope;
        rr = PrometheusText::renderNamed(r, NamedScratch{env.live, env.order}, std::span<char>(env.buf));
        renderAllocs = scope.count();
    }
    EXPECT_EQ(renderAllocs, 0);
    EXPECT_FALSE(rr.overflow);
    EXPECT_GT(rr.length, 0u);
    EXPECT_NE(env.text(rr).find("h_seconds_count{lane=\"0\"} 32\n"), std::string::npos) << env.text(rr);
    {
        metrics::testing::AllocScope scope;
        rr = PrometheusText::renderNamed(r, NamedScratch{env.live, env.order}, std::span<char>(env.buf),
                                         NamedOptions{true});
        renderAllocs = scope.count();
    }
    EXPECT_EQ(renderAllocs, 0);

    // The writer-thread and allocator-thread calls allocate nothing either.
    const Family extra[] = {{20, "x_total", "X.", FamilyType::Counter},
                            {21, "y_seconds", "Y.", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 521, 3}};
    HistogramWriter h2;
    FamilyStatus published{};
    HistogramStatus allocated{};
    bool added = false;
    LabelSet labels;
    int64_t callAllocs = -1;
    {
        metrics::testing::AllocScope scope;
        published = publishFamilies(env.w, extra);
        allocated = allocateHistogram(env.w, 21, 521, "lane=\"1\"", bounds, 3, h2);
        for (int64_t v = 0; v < 8000; v += 100) {
            h.observe(v);
            h2.observe(v);
        }
        added = labels.add("ns", "a\"b") && labels.add("ns_id", "1");
        freeHistogram(env.w, h2);
        callAllocs = scope.count();
    }
    EXPECT_EQ(published, FamilyStatus::Ok);
    EXPECT_EQ(allocated, HistogramStatus::Ok);
    EXPECT_TRUE(added);
    EXPECT_EQ(labels.view(), "ns=\"a\\\"b\",ns_id=\"1\"");
    EXPECT_EQ(callAllocs, 0);
}

TEST(PrometheusNamed, DuplicateNameAcrossPublishesPrintedOnce) {
    Env env(16);
    env.publish({7, "dup_total", "First.", FamilyType::Counter});
    env.publish({9, "dup_total", "Second.", FamilyType::Counter});
    env.slot(7, MetricKind::Counter, "x=\"1\"").add(2);
    env.slot(9, MetricKind::Counter, "x=\"2\"").add(5);
    env.slot(9, MetricKind::Counter, "x=\"3\"").add(6);
    const RenderResult rr = env.render();
    EXPECT_FALSE(rr.overflow);
    EXPECT_EQ(rr.skipped, 2u);
    EXPECT_EQ(env.text(rr), "# HELP dup_total First.\n# TYPE dup_total counter\ndup_total{x=\"1\"} 2\n");
}

TEST(PrometheusNamed, UnterminatedLabelSkipped) {
    Env env(16);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    env.slot(7, MetricKind::Counter, "x=\"a").add(2);
    env.slot(7, MetricKind::Counter, "x=\"b\"").add(3);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.skipped, 1u);
    EXPECT_EQ(env.text(rr), "# HELP a_total A.\n# TYPE a_total counter\na_total{x=\"b\"} 3\n");
}

TEST(PrometheusNamed, ScaledGaugeRegression) {
    Env env(16);
    env.publish({8, "rune_worker_busy_ratio", "Busy.", FamilyType::Gauge, Merge::Max, LabelMode::Set, 0, 6});
    env.publish({9, "rune_delta", "Delta.", FamilyType::Gauge, Merge::Sum, LabelMode::Set, 0, 3});
    env.slot(8, MetricKind::Gauge, "worker=\"0\"").set(500'000);
    env.slot(8, MetricKind::Gauge, "worker=\"1\"").set(0);
    env.slot(9, MetricKind::Gauge, "").set(-2500);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.skipped, 0u);
    EXPECT_EQ(env.text(rr),
              "# HELP rune_worker_busy_ratio Busy.\n# TYPE rune_worker_busy_ratio gauge\n"
              "rune_worker_busy_ratio{worker=\"0\"} 0.5\nrune_worker_busy_ratio{worker=\"1\"} 0\n"
              "# HELP rune_delta Delta.\n# TYPE rune_delta gauge\nrune_delta -2.5\n");
}

TEST(PrometheusNamed, ScaledCounterRegression) {
    Env env(16);
    env.publish({7, "rune_seconds_total", "S.", FamilyType::Counter, Merge::Sum, LabelMode::Set, 0, 9});
    env.slot(7, MetricKind::Counter, "a=\"1\"").add(1'500'000'000);
    env.slot(7, MetricKind::Counter, "a=\"1\"").add(500'000'000);  // two slots of one series sum first: 2
    env.slot(7, MetricKind::Counter, "a=\"2\"").add(1);
    env.slot(7, MetricKind::Counter, "a=\"3\"");
    EXPECT_EQ(env.text(env.render()),
              "# HELP rune_seconds_total S.\n# TYPE rune_seconds_total counter\n"
              "rune_seconds_total{a=\"1\"} 2\nrune_seconds_total{a=\"2\"} 0.000000001\nrune_seconds_total{a=\"3\"} 0\n");
}

TEST(PrometheusNamed, UnscaledOutputUnchangedRegression) {
    Env env(16);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    env.publish({8, "g", "G.", FamilyType::Gauge});
    env.slot(7, MetricKind::Counter, "").add(INT64_MAX);
    env.slot(8, MetricKind::Gauge, "").set(INT64_MIN);
    EXPECT_EQ(env.text(env.render()),
              "# HELP a_total A.\n# TYPE a_total counter\na_total 9223372036854775807\n"
              "# HELP g G.\n# TYPE g gauge\ng -9223372036854775808\n");
}

TEST(PrometheusNamed, UndescribedDroppedAndCountedByDefaultRegression) {
    Env env(32);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    env.publish({5, "h", "H.", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 505, 0});
    env.slot(7, MetricKind::Counter, "").add(1);
    env.slot(42, MetricKind::Counter, "x=\"1\"").add(6);
    env.slot(42, MetricKind::Counter, "x=\"2\"").add(6);
    env.slot(43, MetricKind::Gauge, "").set(-1);
    // The sum type of a histogram is described, not undescribed.
    env.slot(505, MetricKind::Counter, "", 0xFF).add(3);
    const RenderResult rr = env.render();
    EXPECT_FALSE(rr.overflow);
    EXPECT_EQ(rr.undescribed, 3u);
    EXPECT_EQ(rr.skipped, 1u);  // the sum has no bucket base
    EXPECT_EQ(env.text(rr), "# HELP a_total A.\n# TYPE a_total counter\na_total 1\n");
}

TEST(PrometheusNamed, GenericUndescribedOptionPrintsRegIdRegression) {
    Env env(16);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    env.slot(7, MetricKind::Counter, "").add(1);
    env.slot(42, MetricKind::Counter, "x").add(6);
    env.slot(43, MetricKind::Gauge, "g").set(2);
    const RenderResult rr = env.render(1 << 16, NamedOptions{true});
    EXPECT_EQ(rr.undescribed, 0u);
    EXPECT_EQ(rr.skipped, 0u);
    const std::string t = env.text(rr);
    EXPECT_NE(t.find("metrics_counter{type=\"42\",reg_id=\""), std::string::npos) << t;
    EXPECT_NE(t.find("metrics_gauge{type=\"43\",reg_id=\""), std::string::npos) << t;
    EXPECT_NE(t.find("a_total 1\n"), std::string::npos) << t;
}

TEST(PrometheusNamed, UndecodableDescriptorLeavesSlotsUndescribedRegression) {
    Env env(16);
    const int32_t id = 5;
    std::byte key[4];
    std::memcpy(key, &id, 4);
    // A hand-built descriptor with scale 40 does not decode: its family's slots are undescribed.
    ASSERT_EQ(env.w.allocate(kFamilyDescriptorType, MetricKind::Gauge, -1, key, "1\th\th\t40\ts\tl\t505\tH.").status,
              AllocStatus::Ok);
    env.slot(5, MetricKind::Counter, "le=\"+Inf\"", 0).add(1);
    env.slot(505, MetricKind::Counter, "", 0xFF).add(3);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.undescribed, 2u);
    EXPECT_EQ(rr.skipped, 0u);
    EXPECT_EQ(rr.length, 0u);
    const RenderResult generic = env.render(1 << 16, NamedOptions{true});
    EXPECT_EQ(generic.undescribed, 0u);
    EXPECT_NE(env.text(generic).find("metrics_counter{type=\"5\""), std::string::npos);
}

namespace {
// A descriptor written by hand, as a second publishFamilies call or an older process would have left it.
void rawDescriptor(Env& env, int32_t familyTypeId, std::string_view label) {
    std::byte key[4];
    std::memcpy(key, &familyTypeId, 4);
    const AllocResult r = env.w.allocate(kFamilyDescriptorType, MetricKind::Gauge, -1, key, label);
    ASSERT_EQ(r.status, AllocStatus::Ok);
}
}  // namespace

TEST(PrometheusNamed, LowestRegIdDescriptorWinsRegression) {
    Env env(32);
    env.publish({7, "first_total", "First.", FamilyType::Counter});
    env.publish({7, "second_total", "Second.", FamilyType::Counter});  // same typeId, later call: ignored
    env.publish({9, "second_total", "Nine.", FamilyType::Counter});    // the ignored descriptor does not own the name
    env.slot(7, MetricKind::Counter, "").add(2);
    env.slot(9, MetricKind::Counter, "").add(5);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.skipped, 0u);
    EXPECT_EQ(rr.undescribed, 0u);
    EXPECT_EQ(env.text(rr),
              "# HELP first_total First.\n# TYPE first_total counter\nfirst_total 2\n"
              "# HELP second_total Nine.\n# TYPE second_total counter\nsecond_total 5\n");
}

TEST(PrometheusNamed, UndecodableDescriptorDoesNotShadowLaterOneRegression) {
    Env env(32);
    rawDescriptor(env, 7, "1\tbad_total\tc\t40\ts\tl\t0\tBad.");  // lowest regId, but not a descriptor
    env.publish({7, "good_total", "Good.", FamilyType::Counter});
    env.slot(7, MetricKind::Counter, "").add(2);
    EXPECT_EQ(env.text(env.render()), "# HELP good_total Good.\n# TYPE good_total counter\ngood_total 2\n");
}

TEST(PrometheusNamed, FamilyTypeIdBeatsHistogramSumTypeIdRegression) {
    Env env(32);
    env.publish({5, "h", "H.", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 505, 0});
    env.publish({505, "other_total", "O.", FamilyType::Counter});  // a second call: the writer cannot see the first
    HistogramWriter a, b;
    const int64_t bounds[] = {1};
    ASSERT_EQ(allocateHistogram(env.w, 5, 505, "lane=\"0\"", bounds, 0, a), HistogramStatus::Ok);
    ASSERT_EQ(allocateHistogram(env.w, 5, 505, "lane=\"1\"", bounds, 0, b), HistogramStatus::Ok);
    a.observe(3);
    b.observe(4);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.skipped, 2u);  // one per base; the histogram prints nothing, not even its header
    EXPECT_EQ(rr.undescribed, 0u);
    EXPECT_EQ(env.text(rr),
              "# HELP other_total O.\n# TYPE other_total counter\nother_total{lane=\"0\"} 3\nother_total{lane=\"1\"} 4\n");
}

TEST(PrometheusNamed, SharedSumTypeIdAcrossCallsBlocksBothRegression) {
    Env env(32);
    env.publish({5, "ha", "A.", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 505, 0});
    env.publish({6, "hb", "B.", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 505, 0});  // a second call
    env.publish({7, "c_total", "C.", FamilyType::Counter});
    env.slot(7, MetricKind::Counter, "").add(1);
    HistogramWriter a, b;
    const int64_t bounds[] = {1};
    ASSERT_EQ(allocateHistogram(env.w, 5, 505, "", bounds, 0, a), HistogramStatus::Ok);
    ASSERT_EQ(allocateHistogram(env.w, 6, 505, "", bounds, 0, b), HistogramStatus::Ok);
    a.observe(10);
    b.observe(20);
    b.observe(20);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.skipped, 2u);  // one base each; no histogram prints a _sum that mixes the other's
    EXPECT_EQ(rr.undescribed, 0u);
    EXPECT_EQ(env.text(rr), "# HELP c_total C.\n# TYPE c_total counter\nc_total 1\n");
}

TEST(PrometheusNamed, BlockedHistogramLeavesFamilySumsAloneRegression) {
    // The blocked histogram must not read the family's slots as its sums: only its own bases are skipped, and the
    // family's lone slot with a base no histogram has is printed by the family, not counted as an orphan sum.
    Env env(32);
    env.publish({5, "h", "H.", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 505, 0});
    env.publish({505, "other_total", "O.", FamilyType::Counter});
    HistogramWriter a;
    const int64_t bounds[] = {1};
    ASSERT_EQ(allocateHistogram(env.w, 5, 505, "lane=\"0\"", bounds, 0, a), HistogramStatus::Ok);
    env.slot(505, MetricKind::Counter, "lane=\"9\"", 0xFF).add(7);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.skipped, 1u);
    EXPECT_EQ(env.text(rr), "# HELP other_total O.\n# TYPE other_total counter\nother_total{lane=\"0\"} 0\n"
                            "other_total{lane=\"9\"} 7\n");
}

TEST(PrometheusNamed, LegacyRenderSkipsDescriptorsRegression) {
    Env env(16);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    env.publish({8, "g", "G.", FamilyType::Gauge});
    env.slot(8, MetricKind::Gauge, "x").set(4);
    MetricsReader r(env.file);
    const auto rates = metrics::testing::makeRates<16, 4>(r);
    const RenderResult rr = PrometheusText::render(r, *rates, std::span<char>(env.buf));
    const std::string t(env.buf.data(), rr.length);
    EXPECT_FALSE(rr.overflow);
    EXPECT_EQ(t.find("1000306"), std::string::npos) << t;
    EXPECT_EQ(t.find("a_total"), std::string::npos) << t;
    EXPECT_NE(t.find("metrics_gauge{type=\"8\""), std::string::npos) << t;
}

TEST(PrometheusNamed, HelpBackslashEscapedRegression) {
    Env env(16);
    env.publish({7, "a_total", "C:\\dir", FamilyType::Counter});
    env.slot(7, MetricKind::Counter, "").add(1);
    EXPECT_EQ(env.text(env.render()), "# HELP a_total C:\\\\dir\n# TYPE a_total counter\na_total 1\n");
}
