// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "util/json/json_serialization.h"

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "gtest/gtest.h"
#include "platform/api/runtime_options.h"
#include "platform/base/error.h"
#include "platform/test/scoped_runtime_options.h"
#include "util/json/json_serialization_internal.h"

namespace openscreen {
namespace {

using json::internal::JsonBackend;

template <typename Value>
void AssertError(ErrorOr<Value> error_or, Error::Code code) {
  EXPECT_EQ(error_or.error().code(), code);
}

// Runs each test against every JSON backend built into this binary.
class JsonSerializationTest : public testing::TestWithParam<JsonBackend> {
 protected:
  ErrorOr<json::Value> Parse(std::string_view document) {
    return json::internal::Parse(document, GetParam());
  }

  ErrorOr<std::string> Stringify(const json::Value& value) {
    return json::internal::Stringify(value, GetParam());
  }
};

}  // namespace

TEST(JsonSerializationDefaultBackendTest, FollowsRuntimeOptions) {
  RuntimeOptions options;
  options.use_rust_json = true;
  {
    ScopedRuntimeOptions scoped(options);
#if defined(USE_JSON_SERDE)
    EXPECT_EQ(json::internal::GetDefaultJsonBackend(), JsonBackend::kSerde);
#else
    // The serde backend is not built, so jsoncpp is used.
    EXPECT_EQ(json::internal::GetDefaultJsonBackend(), JsonBackend::kJsoncpp);
#endif  // defined(USE_JSON_SERDE)
  }

  options.use_rust_json = false;
  {
    ScopedRuntimeOptions scoped(options);
    EXPECT_EQ(json::internal::GetDefaultJsonBackend(), JsonBackend::kJsoncpp);
  }
}

TEST(JsonSerializationDefaultBackendTest, PublicApiParsesAndStringifies) {
  const auto parsed = json::Parse(R"({"foo": "bar"})");
  ASSERT_TRUE(parsed.is_value());
  EXPECT_EQ(parsed.value()["foo"].asString(), "bar");

  const auto serialized = json::Stringify(json::Value(true));
  ASSERT_TRUE(serialized.is_value());
  EXPECT_EQ(serialized.value(), "true");
}

TEST_P(JsonSerializationTest, MalformedDocumentReturnsParseError) {
  const std::array<std::string, 4> kMalformedDocuments{
      {"", "{", "{ foo: bar }", R"({"foo": "bar", "foo": baz})"}};

  for (auto& document : kMalformedDocuments) {
    AssertError(Parse(document), Error::Code::kJsonParseError);
  }
}

TEST_P(JsonSerializationTest, ValidEmptyDocumentParsedCorrectly) {
  const auto actual = Parse("{}");

  EXPECT_TRUE(actual.is_value());
  EXPECT_EQ(actual.value().getMemberNames().size(), 0u);
}

TEST_P(JsonSerializationTest, ValidDocumentParsedCorrectly) {
  const auto actual = Parse(R"({"foo": "bar", "baz": 1337})");

  EXPECT_TRUE(actual.is_value());
  EXPECT_EQ(actual.value().getMemberNames().size(), 2u);
  EXPECT_EQ(actual.value()["foo"].asString(), "bar");
  EXPECT_EQ(actual.value()["baz"].asInt(), 1337);
}

TEST_P(JsonSerializationTest, ComplexNestedDocumentParsedCorrectly) {
  const auto actual = Parse(
      R"({
        "string": "hello world",
        "int": 42,
        "bool": true,
        "null_val": null,
        "array": [1, "two", false],
        "nested": {"key": "val"}
      })");

  EXPECT_TRUE(actual.is_value());
  const auto& val = actual.value();
  EXPECT_EQ(val["string"].asString(), "hello world");
  EXPECT_EQ(val["int"].asInt(), 42);
  EXPECT_EQ(val["bool"].asBool(), true);
  EXPECT_TRUE(val["null_val"].isNull());
  EXPECT_EQ(val["array"].size(), 3u);
  EXPECT_EQ(val["array"][0].asInt(), 1);
  EXPECT_EQ(val["array"][1].asString(), "two");
  EXPECT_EQ(val["array"][2].asBool(), false);
  EXPECT_EQ(val["nested"]["key"].asString(), "val");
}

TEST_P(JsonSerializationTest, EmptyArrayReturnsBrackets) {
  const auto empty_array = json::Value(json::ValueType::kArray);
  const auto actual = Stringify(empty_array);

  EXPECT_TRUE(actual.is_value());
  EXPECT_EQ(actual.value(), "[]");
}

TEST_P(JsonSerializationTest, NullValueReturnsNull) {
  const auto null_value = json::Value();
  const auto actual = Stringify(null_value);

  EXPECT_TRUE(actual.is_value());
  EXPECT_EQ(actual.value(), "null");
}

TEST_P(JsonSerializationTest, ValidValueReturnsString) {
  const int64_t value = 31337;
  const auto actual = Stringify(json::Value(value));

  EXPECT_TRUE(actual.is_value());
  EXPECT_EQ(actual.value(), "31337");
}

TEST_P(JsonSerializationTest, BooleanValuesStringified) {
  EXPECT_EQ(Stringify(json::Value(true)).value(), "true");
  EXPECT_EQ(Stringify(json::Value(false)).value(), "false");
}

TEST_P(JsonSerializationTest, ArrayAndObjectRoundTrip) {
  const auto parsed = Parse(R"({"numbers":[1,2,3],"tag":"test"})");
  ASSERT_TRUE(parsed.is_value());
  const auto serialized = Stringify(parsed.value());
  ASSERT_TRUE(serialized.is_value());

  const auto reparsed = Parse(serialized.value());
  ASSERT_TRUE(reparsed.is_value());
  EXPECT_EQ(reparsed.value()["tag"].asString(), "test");
  EXPECT_EQ(reparsed.value()["numbers"].size(), 3u);
  EXPECT_EQ(reparsed.value()["numbers"][0].asInt(), 1);
  EXPECT_EQ(reparsed.value()["numbers"][1].asInt(), 2);
  EXPECT_EQ(reparsed.value()["numbers"][2].asInt(), 3);
}

TEST_P(JsonSerializationTest, ParsesObjectKeysWithEscapes) {
  const auto actual = Parse(R"({"quote\"key": 1, "line\nbreak": 2, )"
                            R"("caf\u00e9": 3, "k\u0000ey": 4})");

  ASSERT_TRUE(actual.is_value());
  const json::Value& value = actual.value();
  EXPECT_EQ(value.getMemberNames().size(), 4u);
  EXPECT_EQ(value["quote\"key"].asInt(), 1);
  EXPECT_EQ(value["line\nbreak"].asInt(), 2);
  EXPECT_EQ(value["caf\xC3\xA9"].asInt(), 3);
  EXPECT_EQ(value[std::string("k\0ey", 4)].asInt(), 4);
}

// Values that need care when a backend converts between json::Value and its
// own representation, such as 64-bit integers and embedded NULs.
TEST_P(JsonSerializationTest, EdgeCaseValuesRoundTrip) {
  const std::string value_with_nul("a\0b", 3);
  const std::string key_with_nul("k\0ey", 4);

  json::Value items(json::ValueType::kArray);
  items.append(1);
  items.append("two");
  items.append(json::Value());

  json::Value root(json::ValueType::kObject);
  root["title"] = "example";
  root["negative"] = -42;
  root["int64_min"] = json::Value(std::numeric_limits<int64_t>::min());
  root["uint64_max"] = json::Value(std::numeric_limits<uint64_t>::max());
  root["real"] = 0.1;
  root["integral_real"] = 1.0;
  root["flag"] = false;
  root["with_nul"] = json::Value(value_with_nul);
  root[key_with_nul] = "nul key";
  root["empty_arr"] = json::Value(json::ValueType::kArray);
  root["empty_obj"] = json::Value(json::ValueType::kObject);
  root["nested"]["inner"]["deep"] = "value";
  root["items"] = items;

  const ErrorOr<std::string> serialized = Stringify(root);
  ASSERT_TRUE(serialized.is_value());
  const ErrorOr<json::Value> parsed = Parse(serialized.value());
  ASSERT_TRUE(parsed.is_value());
  const json::Value& value = parsed.value();

  ASSERT_TRUE(value.isObject());
  EXPECT_EQ(value["title"].asString(), "example");
  EXPECT_EQ(value["negative"].asInt(), -42);
  EXPECT_EQ(value["int64_min"].asInt64(), std::numeric_limits<int64_t>::min());
  EXPECT_EQ(value["uint64_max"].type(), json::ValueType::kUInt);
  EXPECT_EQ(value["uint64_max"].asUInt64(),
            std::numeric_limits<uint64_t>::max());
  EXPECT_EQ(value["real"].asDouble(), 0.1);
  EXPECT_EQ(value["integral_real"].type(), json::ValueType::kReal);
  EXPECT_FALSE(value["flag"].asBool());
  EXPECT_EQ(value["with_nul"].asString(), value_with_nul);
  EXPECT_EQ(value[key_with_nul].asString(), "nul key");
  EXPECT_TRUE(value["empty_arr"].isArray());
  EXPECT_TRUE(value["empty_arr"].empty());
  EXPECT_TRUE(value["empty_obj"].isObject());
  EXPECT_TRUE(value["empty_obj"].empty());
  EXPECT_EQ(value["nested"]["inner"]["deep"].asString(), "value");
  ASSERT_EQ(value["items"].size(), 3u);
  EXPECT_EQ(value["items"][0].asInt(), 1);
  EXPECT_EQ(value["items"][1].asString(), "two");
  EXPECT_TRUE(value["items"][2].isNull());
}

TEST_P(JsonSerializationTest, RejectsTrailingCommas) {
  AssertError(Parse(R"({"a": 1,})"), Error::Code::kJsonParseError);
  AssertError(Parse("[1, 2,]"), Error::Code::kJsonParseError);
}

TEST_P(JsonSerializationTest, RejectsComments) {
  AssertError(Parse(R"(/* comment */ {"a": 1})"), Error::Code::kJsonParseError);
  AssertError(Parse("// comment\n{\"a\": 1}"), Error::Code::kJsonParseError);
}

TEST_P(JsonSerializationTest, RejectsDuplicateObjectKeys) {
  AssertError(Parse(R"({"a": 1, "a": 2})"), Error::Code::kJsonParseError);
  AssertError(Parse(R"({"outer": {"x": true, "x": false}})"),
              Error::Code::kJsonParseError);
  // The duplicates do not have to be next to each other.
  AssertError(Parse(R"({"a": 1, "b": 2, "a": 3})"),
              Error::Code::kJsonParseError);
  AssertError(Parse(R"({"a": {"b": 1}, "a": 2})"),
              Error::Code::kJsonParseError);
}

// A key only has to be unique within its own object. Parent, child, and
// sibling objects can use the same key.
TEST_P(JsonSerializationTest, AllowsSameKeyInDifferentObjects) {
  const auto actual = Parse(R"({"a": {"a": 1, "b": {"a": 2}}, "b": {"a": 3}, )"
                            R"("c": [{"a": 4}, {"a": 5}]})");

  ASSERT_TRUE(actual.is_value());
  const json::Value& value = actual.value();
  EXPECT_EQ(value["a"]["a"].asInt(), 1);
  EXPECT_EQ(value["a"]["b"]["a"].asInt(), 2);
  EXPECT_EQ(value["b"]["a"].asInt(), 3);
  ASSERT_EQ(value["c"].size(), 2u);
  EXPECT_EQ(value["c"][0]["a"].asInt(), 4);
  EXPECT_EQ(value["c"][1]["a"].asInt(), 5);
}

#if defined(USE_JSON_SERDE)
TEST(JsonSerializationSerdeTest, StringifyRejectsInvalidUtf8) {
  constexpr std::string_view kInvalidUtf8 = "\xff\xfe";
  AssertError(
      json::internal::Stringify(json::Value(kInvalidUtf8), JsonBackend::kSerde),
      Error::Code::kJsonWriteError);

  constexpr std::string_view kInvalidKey = "\xc0\xaf";
  json::Value obj(json::ValueType::kObject);
  obj[kInvalidKey] = "val";
  AssertError(json::internal::Stringify(obj, JsonBackend::kSerde),
              Error::Code::kJsonWriteError);
}
#endif  // defined(USE_JSON_SERDE)

#if defined(USE_JSON_SERDE)
INSTANTIATE_TEST_SUITE_P(All,
                         JsonSerializationTest,
                         testing::Values(JsonBackend::kJsoncpp,
                                         JsonBackend::kSerde));
#else
INSTANTIATE_TEST_SUITE_P(All,
                         JsonSerializationTest,
                         testing::Values(JsonBackend::kJsoncpp));
#endif  // defined(USE_JSON_SERDE)

}  // namespace openscreen
