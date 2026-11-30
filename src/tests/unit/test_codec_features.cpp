// test_codec_features.cpp — feature registry and import rules (spec S03).

#include "test.h"

#include "codec/features.h"

#include <algorithm>
#include <set>

using namespace userzfs::codec;

TEST(features_registry_matches_spec) {
    const auto& t = featureTable();
    CHECK_EQ(t.size(), size_t(49));
    std::set<std::string_view> names, guids;
    for (const auto& f : t) {
        CHECK(isValidFeatureGuid(f.guid));
        CHECK(names.insert(f.name).second);
        CHECK(guids.insert(f.guid).second);
        for (auto d : f.depends) CHECK(featureByName(d) != nullptr);
    }
    const FeatureInfo* hb = featureByName("hole_birth");
    CHECK(hb && hb->guid == "com.delphix:hole_birth");
    CHECK((hb->flags & kFeatureMos) && (hb->flags & kFeatureActivateOnEnable));
    CHECK(!(hb->flags & kFeatureReadOnlyCompat));
    CHECK(featureByGuid("org.illumos:lz4_compress")->name == "lz4_compress");
    CHECK(featureByName("redacted_datasets")->type == FeatureType::Uint64Array);
    CHECK(featureByName("dynamic_gang_header")->flags & kFeatureNoUpgrade);
    CHECK(featureByName("spacemap_v2")->flags & kFeatureReadOnlyCompat);
}

TEST(features_guid_syntax) {
    CHECK(isValidFeatureGuid("com.example:my_feature"));
    CHECK(isValidFeatureGuid("org.open-zfs:large_blocks"));
    CHECK(!isValidFeatureGuid("nocolon"));
    CHECK(!isValidFeatureGuid("a:b:c"));
    CHECK(!isValidFeatureGuid(":name"));
    CHECK(!isValidFeatureGuid("org.x:"));
    CHECK(!isValidFeatureGuid("Org.x:name"));        // uppercase
    CHECK(!isValidFeatureGuid("org_x:name"));        // '_' before the colon
    CHECK(!isValidFeatureGuid("org.x:na-me"));       // '-' after the colon
    CHECK(!isValidFeatureGuid("org.x:na.me"));       // '.' after the colon
}

TEST(features_dependency_order) {
    auto order = featureWithDependencies("redaction_bookmarks");
    CHECK_EQ(order.back()->name, std::string_view("redaction_bookmarks"));
    auto pos = [&](std::string_view n) {
        return std::find_if(order.begin(), order.end(), [&](auto* f) { return f->name == n; }) - order.begin();
    };
    CHECK_EQ(order.size(), size_t(4));
    CHECK(pos("extensible_dataset") < pos("bookmarks"));
    CHECK(pos("bookmarks") < pos("bookmark_v2"));
    CHECK(featureWithDependencies("nonexistent").empty());
    CHECK_EQ(featureWithDependencies("hole_birth").front()->name, std::string_view("enabled_txg"));
}

// S03 §7, with the registry's support levels (nothing supported yet in M0).
TEST(features_import_rules) {
    auto c = checkImport({}, {{"com.delphix:hole_birth", 0}}, {{"com.delphix:spacemap_v2", 0}});
    CHECK(c.mode == ImportMode::ReadWrite);  // enabled-only features never block
    c = checkImport({"com.delphix:embedded_data"}, {{"com.delphix:embedded_data", 1}}, {});
    CHECK(c.mode == ImportMode::Refuse);
    CHECK_EQ(c.unsupportedForRead.size(), size_t(1));
    c = checkImport({}, {}, {{"com.delphix:spacemap_v2", 1}});
    CHECK(c.mode == ImportMode::ReadOnly);
    c = checkImport({}, {{"com.example:future", 3}}, {});
    CHECK(c.mode == ImportMode::Refuse);
    c = checkImport({}, {}, {{"com.example:future_ro", 1}});
    CHECK(c.mode == ImportMode::ReadOnly);
}
