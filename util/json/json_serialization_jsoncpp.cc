// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>

#include "json/reader.h"
#include "json/value.h"
#include "json/writer.h"
#include "platform/base/error.h"
#include "util/json/json_serialization_internal.h"
#include "util/osp_logging.h"

// The jsoncpp backend for json::Parse() and json::Stringify(). jsoncpp is a
// private dependency of //util: no other code should use its types. This file
// converts between them and json::Value.

namespace openscreen::json::internal {

namespace {

Value FromJsoncpp(const ::Json::Value& in) {
  switch (in.type()) {
    case ::Json::nullValue:
      return Value();
    case ::Json::intValue:
      return Value(static_cast<int64_t>(in.asInt64()));
    case ::Json::uintValue:
      return Value(static_cast<uint64_t>(in.asUInt64()));
    case ::Json::realValue:
      return Value(in.asDouble());
    case ::Json::stringValue: {
      // Use getString() so that strings with embedded NULs are kept whole.
      const char* begin = nullptr;
      const char* end = nullptr;
      if (in.getString(&begin, &end) && begin && end >= begin) {
        return Value(std::string(begin, end));
      }
      return Value(in.asString());
    }
    case ::Json::booleanValue:
      return Value(in.asBool());
    case ::Json::arrayValue: {
      // Place each element by its index, so that missing elements of a sparse
      // jsoncpp array become null.
      Value out(ValueType::kArray);
      out.resize(in.size());
      for (auto it = in.begin(); it != in.end(); ++it) {
        const ::Json::ArrayIndex index = it.index();
        OSP_CHECK_LT(index, out.size());
        out[index] = FromJsoncpp(*it);
      }
      return out;
    }
    case ::Json::objectValue: {
      Value out(ValueType::kObject);
      for (auto it = in.begin(); it != in.end(); ++it) {
        // Use memberName() so that keys with embedded NULs are kept whole.
        const char* end = nullptr;
        const char* begin = it.memberName(&end);
        const std::string key =
            (begin && end >= begin) ? std::string(begin, end) : it.name();
        out[key] = FromJsoncpp(*it);
      }
      return out;
    }
  }
  return Value();
}

::Json::Value ToJsoncpp(const Value& in) {
  switch (in.type()) {
    case ValueType::kNull:
      return ::Json::Value(::Json::nullValue);
    case ValueType::kInt:
      return ::Json::Value(static_cast<::Json::Value::Int64>(in.asInt64()));
    case ValueType::kUInt:
      return ::Json::Value(static_cast<::Json::Value::UInt64>(in.asUInt64()));
    case ValueType::kReal:
      return ::Json::Value(in.asDouble());
    case ValueType::kString: {
      const char* begin = nullptr;
      const char* end = nullptr;
      if (!in.getString(&begin, &end) || !begin) {
        return ::Json::Value("");
      }
      return ::Json::Value(begin, end);
    }
    case ValueType::kBoolean:
      return ::Json::Value(in.asBool());
    case ValueType::kArray: {
      ::Json::Value out(::Json::arrayValue);
      for (const Value& item : in) {
        out.append(ToJsoncpp(item));
      }
      return out;
    }
    case ValueType::kObject: {
      ::Json::Value out(::Json::objectValue);
      for (const std::string& key : in.getMemberNames()) {
        out[key] = ToJsoncpp(in[key]);
      }
      return out;
    }
  }
  return ::Json::Value(::Json::nullValue);
}

}  // namespace

ErrorOr<Value> ParseWithJsoncpp(std::string_view document) {
  ::Json::CharReaderBuilder builder;
  ::Json::CharReaderBuilder::strictMode(&builder.settings_);
  if (document.empty()) {
    return ErrorOr<Value>(Error::Code::kJsonParseError, "empty document");
  }

  ::Json::Value root_node;
  std::string error_msg;
  std::unique_ptr<::Json::CharReader> reader(builder.newCharReader());
  const bool succeeded = reader->parse(&*document.begin(), &*document.end(),
                                       &root_node, &error_msg);
  if (!succeeded) {
    return ErrorOr<Value>(Error::Code::kJsonParseError, error_msg);
  }

  return FromJsoncpp(root_node);
}

ErrorOr<std::string> StringifyWithJsoncpp(const Value& value) {
  ::Json::StreamWriterBuilder factory;
#ifndef _DEBUG
  // Default is to "pretty print" the output JSON in a human readable
  // format. On non-debug builds, we can remove pretty printing by simply
  // getting rid of all indentation.
  factory["indentation"] = "";
#endif

  std::unique_ptr<::Json::StreamWriter> const writer(factory.newStreamWriter());
  std::ostringstream stream;
  writer->write(ToJsoncpp(value), &stream);

  if (!stream) {
    // Note: jsoncpp doesn't give us more information about what actually
    // went wrong, just says to "check the stream". However, failures on
    // the stream should be rare, as we do not throw any errors in the jsoncpp
    // library.
    return ErrorOr<std::string>(Error::Code::kJsonWriteError, "Invalid stream");
  }

  return stream.str();
}

}  // namespace openscreen::json::internal
