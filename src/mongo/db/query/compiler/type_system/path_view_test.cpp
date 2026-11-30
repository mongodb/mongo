// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/type_system/path_view.h"

#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"

#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace mongo::pipeline::type_system {
namespace {

using namespace std::literals::string_view_literals;
using namespace mongo::unittest::match;

static_assert(std::is_convertible_v<std::string_view, PathView>);
static_assert(std::is_convertible_v<const FieldRef&, PathView>);
static_assert(std::is_convertible_v<const FieldPath&, PathView>);
static_assert(std::is_constructible_v<PathView, const FieldPath&>);
static_assert(std::is_constructible_v<PathView, const char*>);
static_assert(std::is_constructible_v<PathView, const std::string&>);
static_assert(std::is_trivially_copyable_v<PathView>);
static_assert(sizeof(PathView) == sizeof(std::string_view));

TEST(PathViewTest, RejectsEmbeddedNullBytes) {
    for (std::string_view path : {"\0"sv, "a\0b"sv, "a.b\0"sv}) {
        ASSERT_TASSERT_CODE(PathView{path}, 13764301);
        ASSERT_TASSERT_CODE(PathView{std::string(path)}, 13764301);
    }
}

TEST(PathViewTest, ReferencesStringStorage) {
    const std::string source = "a.b";
    const PathView view{std::string_view{source}};
    EXPECT_EQ(view.fullPath(), "a.b"sv);
    EXPECT_EQ(view.fullPath().data(), source.data());
}

TEST(PathViewTest, ReferencesStdStringStorage) {
    const std::string source = "a.b";
    const PathView view = source;
    EXPECT_EQ(view.fullPath(), "a.b"sv);
    EXPECT_EQ(view.fullPath().data(), source.data());
}

TEST(PathViewTest, ReferencesCharStorage) {
    const char* source = "a.b";
    const PathView view = source;
    EXPECT_EQ(view.fullPath(), "a.b"sv);
    EXPECT_EQ(view.fullPath().data(), source);
}

TEST(PathViewTest, ReferencesFieldRefStorage) {
    const FieldRef source{"a.b"};
    const auto serialized = source.dottedField();
    const PathView view = source;
    EXPECT_EQ(view.fullPath(), "a.b"sv);
    EXPECT_EQ(view.fullPath().data(), serialized.data());
}

TEST(PathViewTest, ReferencesFieldPathStorage) {
    const FieldPath source{"a.b"};
    const PathView view = source;
    EXPECT_EQ(view.fullPath(), "a.b"sv);
    EXPECT_EQ(view.fullPath().data(), source.fullPath().data());
}

TEST(PathViewTest, NullEmptyViewNormalizesAtConstruction) {
    const PathView view{std::string_view{}};
    EXPECT_EQ(view.fullPath(), ""sv);
    EXPECT_NE(view.fullPath().data(), nullptr);
}

TEST(PathViewTest, EmptyFieldRefNormalizesAtConstruction) {
    const FieldRef source;
    const PathView view = source;
    EXPECT_EQ(view.fullPath(), ""sv);
    EXPECT_NE(view.fullPath().data(), nullptr);
}

TEST(PathViewTest, EqualPathsCompareEqual) {
    const PathView lhs{"a.b"sv};
    const PathView rhs{"a.b"sv};
    EXPECT_TRUE(lhs == rhs);
}

TEST(PathViewTest, DifferentPathsCompareUnequal) {
    const PathView lhs{"a.b"sv};
    const PathView rhs{"a.c"sv};
    EXPECT_TRUE(lhs != rhs);
}

TEST(PathViewTest, NormalizedEmptyPathsCompareEqual) {
    const PathView lhs{std::string_view{}};
    const PathView rhs{""sv};
    EXPECT_TRUE(lhs == rhs);
}

TEST(PathViewTest, NullEmptyViewHasOneComponent) {
    const std::vector<std::string_view> parts = PathView{std::string_view{}}.components();
    EXPECT_THAT(parts, ElementsAre(""sv));
}

TEST(PathViewTest, LiteralEmptyViewHasOneComponent) {
    const std::vector<std::string_view> parts = PathView{""sv}.components();
    EXPECT_THAT(parts, ElementsAre(""sv));
}

TEST(PathViewTest, DotsRetainEmptyComponents) {
    const std::vector<std::string_view> parts = PathView{".."sv}.components();
    EXPECT_THAT(parts, ElementsAre(""sv, ""sv, ""sv));
}

TEST(PathViewTest, MixedPathRetainsEmptyComponents) {
    const std::vector<std::string_view> parts = PathView{".a..b."sv}.components();
    EXPECT_THAT(parts, ElementsAre(""sv, "a"sv, ""sv, "b"sv, ""sv));
}

TEST(PathViewTest, ComponentsRespectViewBounds) {
    const std::string source = "prefix.a.b.suffix";
    const auto path = std::string_view{source}.substr(source.find("a.b"), "a.b"sv.size());
    const std::vector<std::string_view> parts = PathView{path}.components();
    EXPECT_THAT(parts, ElementsAre("a"sv, "b"sv));
    EXPECT_EQ(parts.front().data(), path.data());
}

TEST(PathViewTest, FrontSelectsFirstComponent) {
    EXPECT_EQ(PathView{"a.b.c"sv}.front(), "a"sv);
    EXPECT_EQ(PathView{"a"sv}.front(), "a"sv);
}

TEST(PathViewTest, FrontRetainsEmptyComponent) {
    EXPECT_EQ(PathView{""sv}.front(), ""sv);
    EXPECT_EQ(PathView{".a"sv}.front(), ""sv);
}

TEST(PathViewTest, TailSelectsSuffix) {
    const auto result = PathView{"a.b.c"sv}.tail();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), "b.c"sv);
}

TEST(PathViewTest, TailRetainsEmptyComponent) {
    const auto result = PathView{"a."sv}.tail();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), ""sv);
}

TEST(PathViewTest, TailExhaustsEmptyPath) {
    EXPECT_FALSE(PathView{""sv}.tail());
}

TEST(PathViewTest, TailExhaustsAllComponents) {
    EXPECT_FALSE(PathView{"a"sv}.tail());
}

TEST(PathViewTest, TailZeroPreservesPath) {
    const auto result = PathView{"a.b"sv}.tail(0);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), "a.b"sv);
}

TEST(PathViewTest, TailCountSelectsSuffix) {
    const auto result = PathView{"a.b.c"sv}.tail(2);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), "c"sv);
}

TEST(PathViewTest, TailCountExhaustsAllComponents) {
    EXPECT_FALSE(PathView{"a.b.c"sv}.tail(3));
}

TEST(PathViewTest, TailExcessReturnsNone) {
    EXPECT_FALSE(PathView{"a.b"sv}.tail(std::numeric_limits<size_t>::max()));
}

TEST(PathViewTest, TailReferencesSourceStorage) {
    const std::string source = "prefix.a.b.suffix";
    const auto path = std::string_view{source}.substr(source.find("a.b"), "a.b"sv.size());
    const auto result = PathView{path}.tail();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), "b"sv);
    EXPECT_EQ(result->fullPath().data(), path.data() + "a."sv.size());
}

TEST(PathViewTest, TakeFirstZeroReturnsNone) {
    EXPECT_FALSE(PathView{"a.b"sv}.takeFirst(0));
}

TEST(PathViewTest, TakeFirstSelectsPrefix) {
    const auto result = PathView{"a.b.c"sv}.takeFirst(2);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), "a.b"sv);
}

TEST(PathViewTest, TakeFirstRetainsEmptyComponent) {
    const auto result = PathView{".a"sv}.takeFirst(1);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), ""sv);
}

TEST(PathViewTest, TakeFirstAllPreservesPath) {
    const auto result = PathView{"a.b.c"sv}.takeFirst(3);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), "a.b.c"sv);
}

TEST(PathViewTest, TakeFirstExcessPreservesPath) {
    const auto result = PathView{"a.b"sv}.takeFirst(std::numeric_limits<size_t>::max());
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), "a.b"sv);
}

TEST(PathViewTest, TakeFirstPreservesEmptyPath) {
    const auto result = PathView{std::string_view{}}.takeFirst(1);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), ""sv);
}

TEST(PathViewTest, BackSelectsLastComponent) {
    EXPECT_EQ(PathView{"a.b.c"sv}.back(), "c"sv);
    EXPECT_EQ(PathView{"a"sv}.back(), "a"sv);
}

TEST(PathViewTest, BackRetainsEmptyComponent) {
    EXPECT_EQ(PathView{""sv}.back(), ""sv);
    EXPECT_EQ(PathView{"a."sv}.back(), ""sv);
}

TEST(PathViewTest, RemoveLastSelectsPrefix) {
    const auto result = PathView{"a.b.c"sv}.removeLast();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), "a.b"sv);
}

TEST(PathViewTest, RemoveLastRetainsEmptyComponent) {
    const auto result = PathView{".a"sv}.removeLast();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), ""sv);
}

TEST(PathViewTest, RemoveLastExhaustsEmptyPath) {
    EXPECT_FALSE(PathView{""sv}.removeLast());
}

TEST(PathViewTest, RemoveLastExhaustsAllComponents) {
    EXPECT_FALSE(PathView{"a"sv}.removeLast());
}

TEST(PathViewTest, RemovedPrefixReferencesSourceStorage) {
    const std::string source = "prefix.a.b.suffix";
    const auto path = std::string_view{source}.substr(source.find("a.b"), "a.b"sv.size());
    const auto result = PathView{path}.removeLast();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->fullPath(), "a"sv);
    EXPECT_EQ(result->fullPath().data(), path.data());
}

TEST(PathViewTest, IsPrefixOf) {
    ASSERT_TRUE(PathView("a").isPrefixOf("a"));
    ASSERT_TRUE(PathView("a").isPrefixOf("a.b"));
    ASSERT_TRUE(PathView("a.b").isPrefixOf("a.b.c"));
    ASSERT_FALSE(PathView("a.b").isPrefixOf("a"));
    ASSERT_FALSE(PathView("a").isPrefixOf("ab"));
    ASSERT_FALSE(PathView("a.b").isPrefixOf("a.bc"));
    ASSERT_FALSE(PathView("a.b").isPrefixOf("a.c"));
    ASSERT_FALSE(PathView("b").isPrefixOf("a.b"));
}

TEST(PathViewTest, IsPrefixOfWithEmptyComponents) {
    ASSERT_TRUE(PathView("").isPrefixOf(""));
    ASSERT_TRUE(PathView("").isPrefixOf(".a"));
    ASSERT_FALSE(PathView("").isPrefixOf("a"));
    ASSERT_TRUE(PathView("a").isPrefixOf("a."));
    ASSERT_TRUE(PathView("a.").isPrefixOf("a..b"));
    ASSERT_FALSE(PathView("a.").isPrefixOf("a.b"));
}

}  // namespace
}  // namespace mongo::pipeline::type_system
