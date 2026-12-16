#include "TestDir.h"
#include "TestHelpers.h"

#include "metrics/Families.h"
#include "metrics/MetricsFile.h"
#include "metrics/MetricsReader.h"
#include "metrics/MetricsWriter.h"
#ifdef __linux__  // SystemMetrics.h reads /proc through getdents64
#include "metrics/SystemMetrics.h"
#endif

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace metrics;

namespace {
struct Env {
    metrics::testing::TestDir dir;
    MetricsFile file;
    std::vector<int32_t> stack;
    MetricsWriter w;
    explicit Env(int32_t n) : stack(static_cast<size_t>(n) + 1) {
        const std::string p = dir.path("f.dat");
        CreateParams cp{p.c_str(), n, n, 1, 1, {}};
        EXPECT_EQ(MetricsFile::create(cp, file), FileStatus::Ok);
        w = metrics::testing::makeWriter(file, stack);
    }
};
}  // namespace

TEST(Families, DescriptorRoundTrip) {
    Env env(8);
    const Family row{7, "a_total", "A things.", FamilyType::Counter};
    ASSERT_EQ(publishFamilies(env.w, std::span<const Family>(&row, 1)), FamilyStatus::Ok);
    MetricsReader r(env.file);
    int count = 0;
    r.forEachLive([&](const Live& l) {
        ++count;
        EXPECT_EQ(l.typeId, 1'000'306);
        ASSERT_EQ(l.keyLength, 4);
        EXPECT_EQ(l.keyBytes[0], std::byte{7});
        EXPECT_EQ(l.keyBytes[1], std::byte{0});
        EXPECT_EQ(l.keyBytes[2], std::byte{0});
        EXPECT_EQ(l.keyBytes[3], std::byte{0});
        EXPECT_EQ(l.label(), "1\ta_total\tc\t0\ts\tl\t0\tA things.");
        FamilyView v{};
        ASSERT_TRUE(decodeFamily(l, v));
        EXPECT_EQ(v.typeId, 7);
        EXPECT_EQ(v.name, "a_total");
        EXPECT_EQ(v.help, "A things.");
        EXPECT_EQ(v.type, FamilyType::Counter);
        EXPECT_EQ(v.merge, Merge::Sum);
        EXPECT_EQ(v.labels, LabelMode::Set);
        EXPECT_EQ(v.sumTypeId, 0);
        EXPECT_EQ(v.scaleExp, 0);
    });
    EXPECT_EQ(count, 1);
}

TEST(Families, DescriptorRoundTripAllFields) {
    Env env(8);
    const Family row{9, "h_seconds", "Latency.", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 509, 9};
    ASSERT_EQ(publishFamilies(env.w, std::span<const Family>(&row, 1)), FamilyStatus::Ok);
    MetricsReader r(env.file);
    r.forEachLive([&](const Live& l) {
        EXPECT_EQ(l.label(), "1\th_seconds\th\t9\ts\tl\t509\tLatency.");
        FamilyView v{};
        ASSERT_TRUE(decodeFamily(l, v));
        EXPECT_EQ(v.type, FamilyType::Histogram);
        EXPECT_EQ(v.merge, Merge::Sum);
        EXPECT_EQ(v.labels, LabelMode::Set);
        EXPECT_EQ(v.sumTypeId, 509);
        EXPECT_EQ(v.scaleExp, 9);
    });
}

TEST(Families, DescriptorRoundTripMaxAndNoLabelsRegression) {
    Env env(8);
    const Family row{9, "g_level", "Level.", FamilyType::Gauge, Merge::Max, LabelMode::None, 0, 3};
    ASSERT_EQ(publishFamilies(env.w, std::span<const Family>(&row, 1)), FamilyStatus::Ok);
    MetricsReader r(env.file);
    int n = 0;
    r.forEachLive([&](const Live& l) {
        ++n;
        EXPECT_EQ(l.label(), "1\tg_level\tg\t3\tm\tn\t0\tLevel.");
        FamilyView v{};
        ASSERT_TRUE(decodeFamily(l, v));
        EXPECT_EQ(v.merge, Merge::Max);
        EXPECT_EQ(v.labels, LabelMode::None);
        EXPECT_EQ(v.scaleExp, 3);
    });
    EXPECT_EQ(n, 1);
}

TEST(Families, RefusalsAllocateNothing) {
    Env env(8);
    int32_t failed = -2;
    {
        const std::string longHelp(400, 'h');
        const Family row{1, "a", longHelp, FamilyType::Counter};
        EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&row, 1), &failed), FamilyStatus::TooLong);
        EXPECT_EQ(failed, 0);
    }
    {
        const Family row{1, "1abc", "x", FamilyType::Counter};
        EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&row, 1)), FamilyStatus::BadName);
    }
    {
        const Family row{1, "abc", "x\ny", FamilyType::Counter};
        EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&row, 1)), FamilyStatus::BadHelp);
    }
    {
        const Family rows[] = {{7, "a", "x", FamilyType::Counter}, {7, "b", "x", FamilyType::Counter}};
        EXPECT_EQ(publishFamilies(env.w, rows, &failed), FamilyStatus::Duplicate);
        EXPECT_EQ(failed, 1);
    }
    {
        const Family rows[] = {{7, "a", "x", FamilyType::Counter}, {8, "a", "x", FamilyType::Counter}};
        EXPECT_EQ(publishFamilies(env.w, rows, &failed), FamilyStatus::Duplicate);  // same name
        EXPECT_EQ(failed, 1);
    }
    {
        const Family row{7, "h", "x", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 0, 0};
        EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&row, 1)), FamilyStatus::BadHistogram);
        const Family same{7, "h", "x", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 7, 0};
        EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&same, 1)), FamilyStatus::BadHistogram);
        const Family scale{7, "h", "x", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 8, 10};
        EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&scale, 1)), FamilyStatus::BadScale);
    }
    EXPECT_EQ(env.w.allocatedCount(), 0);
}

TEST(Families, ScaleAboveNineRefusedForEveryTypeRegression) {
    Env env(8);
    for (const FamilyType t : {FamilyType::Counter, FamilyType::Gauge}) {
        const Family ok{7, "a", "x", t, Merge::Sum, LabelMode::Set, 0, 9};
        const Family bad{7, "a", "x", t, Merge::Sum, LabelMode::Set, 0, 10};
        int32_t failed = -2;
        EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&bad, 1), &failed), FamilyStatus::BadScale);
        EXPECT_EQ(failed, 0);
        EXPECT_EQ(env.w.allocatedCount(), 0);
        EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&ok, 1)), FamilyStatus::Ok);
        EXPECT_EQ(env.w.allocatedCount(), 1);
        MetricsReader r(env.file);
        r.forEachLive([&](const Live& l) {
            FamilyView v{};
            ASSERT_TRUE(decodeFamily(l, v));
            EXPECT_EQ(v.scaleExp, 9);
        });
        int32_t slot = -1;
        r.forEachLive([&](const Live& l) { slot = l.slot; });
        ASSERT_EQ(env.w.free(slot), FreeStatus::Ok);
    }
    const Family h{7, "h", "x", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 8, 10};
    EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&h, 1)), FamilyStatus::BadScale);
}

TEST(Families, DecodeRejectsScaleAboveNineRegression) {
    Env env(4);
    const std::byte key[4] = {std::byte{1}, {}, {}, {}};
    const auto decodes = [&](std::string_view label) {
        const AllocResult a = env.w.allocate(kFamilyDescriptorType, MetricKind::Gauge, -1, key, label);
        EXPECT_EQ(a.status, AllocStatus::Ok);
        MetricsReader r(env.file);
        FamilyView v{};
        const bool ok = decodeFamily(std::get<Live>(r.read(a.writer.slot())), v);
        EXPECT_EQ(env.w.free(a.writer.slot()), FreeStatus::Ok);
        return ok;
    };
    EXPECT_TRUE(decodes("1\ta\tg\t9\ts\tl\t0\th"));
    EXPECT_FALSE(decodes("1\ta\tg\t10\ts\tl\t0\th"));
    EXPECT_FALSE(decodes("1\ta\tg\t40\ts\tl\t0\th"));
    EXPECT_FALSE(decodes("1\ta\tg\t255\ts\tl\t0\th"));
}

TEST(Families, ReservedTypeIdsRefused) {
    Env env(8);
    for (const int32_t id : {0, -1, kFamilyDescriptorType}) {
        const Family row{id, "a", "x", FamilyType::Counter};
        EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&row, 1)), FamilyStatus::BadName) << id;
    }
    const Family h{7, "h", "x", FamilyType::Histogram, Merge::Sum, LabelMode::Set, kFamilyDescriptorType, 0};
    EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&h, 1)), FamilyStatus::BadHistogram);
    EXPECT_EQ(env.w.allocatedCount(), 0);
}

TEST(Families, FullFreesWhatItAllocated) {
    Env env(2);
    const Family rows[] = {{1, "a", "x", FamilyType::Counter},
                           {2, "b", "x", FamilyType::Counter},
                           {3, "c", "x", FamilyType::Counter}};
    int32_t failed = -2;
    EXPECT_EQ(publishFamilies(env.w, rows, &failed), FamilyStatus::Full);
    EXPECT_EQ(failed, 2);
    EXPECT_EQ(env.w.allocatedCount(), 0);
    MetricsReader r(env.file);
    int live = 0;
    r.forEachLive([&](const Live&) { ++live; });
    EXPECT_EQ(live, 0);
    // The slots are reusable.
    EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(rows, 2)), FamilyStatus::Ok);
    EXPECT_EQ(env.w.allocatedCount(), 2);
}

TEST(Families, DecodeRejectsMalformed) {
    Env env(4);
    const std::byte key[4] = {std::byte{1}, {}, {}, {}};
    FamilyView v{};
    const auto decodesKey = [&](int32_t typeId, std::span<const std::byte> k, std::string_view label) {
        const AllocResult a = env.w.allocate(typeId, MetricKind::Gauge, -1, k, label);
        EXPECT_EQ(a.status, AllocStatus::Ok);
        MetricsReader r(env.file);
        const bool ok = decodeFamily(std::get<Live>(r.read(a.writer.slot())), v);
        EXPECT_EQ(env.w.free(a.writer.slot()), FreeStatus::Ok);
        return ok;
    };
    const auto decodes = [&](int32_t typeId, std::string_view label) { return decodesKey(typeId, key, label); };
    EXPECT_TRUE(decodes(kFamilyDescriptorType, "1\ta\tc\t0\ts\tl\t0\t"));
    EXPECT_FALSE(decodes(kFamilyDescriptorType, "1\ta\tc\t0\ts\tl\t0"));        // no help field
    EXPECT_FALSE(decodes(kFamilyDescriptorType, "1\ta\tx\t0\ts\tl\t0\th"));     // bad type
    EXPECT_FALSE(decodes(kFamilyDescriptorType, "1\t1a\tc\t0\ts\tl\t0\th"));    // bad name
    EXPECT_FALSE(decodes(kFamilyDescriptorType, "1\ta\tc\tq\ts\tl\t0\th"));     // bad scale
    EXPECT_FALSE(decodes(42, "1\ta\tc\t0\ts\tl\t0\th"));                        // not a descriptor
    EXPECT_FALSE(decodes(kFamilyDescriptorType, "1\ta\tc\t10\ts\tl\t0\th"));    // scale above 9
    EXPECT_FALSE(decodes(kFamilyDescriptorType, "1\ta\tc\t40\ts\tl\t0\th"));
    EXPECT_FALSE(decodes(kFamilyDescriptorType, "1\ta\tc\t0\tx\tl\t0\th"));     // bad merge char
    EXPECT_FALSE(decodes(kFamilyDescriptorType, "1\ta\tc\t0\tss\tl\t0\th"));
    EXPECT_FALSE(decodes(kFamilyDescriptorType, "1\ta\tc\t0\ts\tx\t0\th"));     // bad label-mode char
    EXPECT_FALSE(decodes(kFamilyDescriptorType, "1\ta\tc\t0\ts\tl\tq\th"));     // bad sum typeId
    const std::byte shortKey[1] = {std::byte{1}};
    const std::byte longKey[5] = {std::byte{1}, {}, {}, {}, {}};
    EXPECT_FALSE(decodesKey(kFamilyDescriptorType, shortKey, "1\ta\tc\t0\ts\tl\t0\th"));  // keyLength != 4
    EXPECT_FALSE(decodesKey(kFamilyDescriptorType, longKey, "1\ta\tc\t0\ts\tl\t0\th"));
    EXPECT_FALSE(decodesKey(kFamilyDescriptorType, {}, "1\ta\tc\t0\ts\tl\t0\th"));
}

TEST(Families, DecodeRequiresVersionOneRegression) {
    Env env(4);
    const std::byte key[4] = {std::byte{1}, {}, {}, {}};
    FamilyView v{};
    const auto decodes = [&](std::string_view label) {
        const AllocResult a = env.w.allocate(kFamilyDescriptorType, MetricKind::Gauge, -1, key, label);
        EXPECT_EQ(a.status, AllocStatus::Ok);
        MetricsReader r(env.file);
        const bool ok = decodeFamily(std::get<Live>(r.read(a.writer.slot())), v);
        EXPECT_EQ(env.w.free(a.writer.slot()), FreeStatus::Ok);
        return ok;
    };
    EXPECT_TRUE(decodes("1\ta\tc\t0\ts\tl\t0\th"));
    EXPECT_FALSE(decodes("2\ta\tc\t0\ts\tl\t0\th"));
    EXPECT_FALSE(decodes("0\ta\tc\t0\ts\tl\t0\th"));
    EXPECT_FALSE(decodes("01\ta\tc\t0\ts\tl\t0\th"));
    EXPECT_FALSE(decodes("\ta\tc\t0\ts\tl\t0\th"));
    EXPECT_FALSE(decodes("a\tc\t0\ts\tl\t0\th"));  // the 2.1 format, no version field
    EXPECT_FALSE(decodes("1 \ta\tc\t0\ts\tl\t0\th"));
}

namespace {
// publishFamilies must refuse the row, name the row, and leave the file untouched.
void expectRefused(Env& env, std::span<const Family> rows, FamilyStatus want, int32_t wantRow = 0) {
    int32_t failed = -2;
    EXPECT_EQ(publishFamilies(env.w, rows, &failed), want);
    EXPECT_EQ(failed, wantRow);
    EXPECT_EQ(env.w.allocatedCount(), 0);
}
void expectRefused(Env& env, const Family& row, FamilyStatus want) {
    expectRefused(env, std::span<const Family>(&row, 1), want);
}
}  // namespace

TEST(Families, MaxMergeOnlyForGaugesRegression) {
    Env env(8);
    expectRefused(env, Family{1, "a", "x", FamilyType::Counter, Merge::Max}, FamilyStatus::BadMerge);
    expectRefused(env, Family{1, "a", "x", FamilyType::Histogram, Merge::Max, LabelMode::Set, 2, 0},
                  FamilyStatus::BadMerge);
    const Family gauge{1, "a", "x", FamilyType::Gauge, Merge::Max};
    EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&gauge, 1)), FamilyStatus::Ok);
}

TEST(Families, EnumeratorsOutOfRangeRegression) {
    Env env(8);
    for (const int v : {0, 4, 200}) {
        expectRefused(env, Family{1, "a", "x", static_cast<FamilyType>(v)}, FamilyStatus::BadType);
    }
    expectRefused(env, Family{1, "a", "x", FamilyType::Counter, static_cast<Merge>(2)}, FamilyStatus::BadType);
    expectRefused(env, Family{1, "a", "x", FamilyType::Counter, Merge::Sum, static_cast<LabelMode>(2)},
                  FamilyStatus::BadType);
    expectRefused(env, Family{1, "a", "x", FamilyType::Gauge, static_cast<Merge>(255)}, FamilyStatus::BadType);
}

TEST(Families, SumTypeIdRulesRegression) {
    Env env(8);
    expectRefused(env, Family{1, "a", "x", FamilyType::Counter, Merge::Sum, LabelMode::Set, 5, 0},
                  FamilyStatus::BadHistogram);
    expectRefused(env, Family{1, "a", "x", FamilyType::Gauge, Merge::Sum, LabelMode::Set, 5, 0},
                  FamilyStatus::BadHistogram);
    expectRefused(env, Family{1, "a", "x", FamilyType::Counter, Merge::Sum, LabelMode::Set, -1, 0},
                  FamilyStatus::BadHistogram);
    expectRefused(env, Family{1, "a", "x", FamilyType::Histogram, Merge::Sum, LabelMode::Set, -1, 0},
                  FamilyStatus::BadHistogram);
    expectRefused(env, Family{1, "h", "x", FamilyType::Histogram, Merge::Sum, LabelMode::None, 2, 0},
                  FamilyStatus::BadHistogram);
}

TEST(Families, ReservedAndSuffixedNamesRegression) {
    Env env(8);
    for (const char* n : {"__x", "__", "__name__"}) {
        expectRefused(env, Family{1, n, "x", FamilyType::Counter}, FamilyStatus::BadName);
    }
    for (const char* n : {"x_bucket", "x_sum", "x_count", "_bucket"}) {
        expectRefused(env, Family{1, n, "x", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 2, 0},
                      FamilyStatus::BadName);
    }
    for (const char* n : {"metrics_counter", "metrics_gauge", "metrics_rate_per_second"}) {
        for (const FamilyType t : {FamilyType::Counter, FamilyType::Gauge}) {
            expectRefused(env, Family{1, n, "x", t}, FamilyStatus::BadName);
        }
        expectRefused(env, Family{1, n, "x", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 2, 0},
                      FamilyStatus::BadName);
    }
    // Only histograms are bound by the suffix rule, and a single leading underscore is fine.
    for (const Family& ok : {Family{1, "x_sum", "x", FamilyType::Counter}, Family{2, "x_count", "x", FamilyType::Gauge},
                             Family{3, "_x", "x", FamilyType::Counter}}) {
        EXPECT_EQ(publishFamilies(env.w, std::span<const Family>(&ok, 1)), FamilyStatus::Ok) << ok.name;
    }
}

TEST(Families, RefusalNamesTheRowAmongSeveralRegression) {
    Env env(8);
    const Family rows[] = {{1, "a", "x", FamilyType::Counter},
                           {2, "b", "x", FamilyType::Counter},
                           {3, "c", "x", FamilyType::Counter, Merge::Max}};
    expectRefused(env, rows, FamilyStatus::BadMerge, 2);
}

TEST(Families, SystemMetricsTableMatchesTypeIds) {
#ifdef __linux__
    static_assert(kSystemMetricsFamilies[0].typeId == SystemMetrics::kTypeOpenFds);
    static_assert(kSystemMetricsFamilies[1].typeId == SystemMetrics::kTypeThreads);
    static_assert(kSystemMetricsFamilies[2].typeId == SystemMetrics::kTypeResidentBytes);
    static_assert(kSystemMetricsFamilies[3].typeId == SystemMetrics::kTypeVirtualBytes);
    static_assert(kSystemMetricsFamilies[4].typeId == SystemMetrics::kTypeReadErrors);
#endif
    for (size_t i = 0; i < kSystemMetricsFamilies.size(); ++i) {
        EXPECT_EQ(kSystemMetricsFamilies[i].typeId, 1'000'301 + static_cast<int32_t>(i));
        EXPECT_EQ(kSystemMetricsFamilies[i].labels, LabelMode::None);
    }
    Env env(8);
    EXPECT_EQ(publishFamilies(env.w, kSystemMetricsFamilies), FamilyStatus::Ok);
    EXPECT_EQ(env.w.allocatedCount(), 5);
}
