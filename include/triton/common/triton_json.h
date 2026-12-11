// Copyright 2020-2026, NVIDIA CORPORATION & AFFILIATES. All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions
// are met:
//  * Redistributions of source code must retain the above copyright
//    notice, this list of conditions and the following disclaimer.
//  * Redistributions in binary form must reproduce the above copyright
//    notice, this list of conditions and the following disclaimer in the
//    documentation and/or other materials provided with the distribution.
//  * Neither the name of NVIDIA CORPORATION nor the names of its
//    contributors may be used to endorse or promote products derived
//    from this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS ``AS IS'' AND ANY
// EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
// PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR
// CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
// EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
// PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
// OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
#pragma once

#ifdef _WIN32
// Remove GetObject definition from windows.h, which prevents calls to
// RapidJSON's GetObject.
// https://github.com/Tencent/rapidjson/issues/1448
#undef GetObject
#include <rapidjson/document.h>
#else
// Disable class-memaccess warning to facilitate compilation with gcc>7
// https://github.com/Tencent/rapidjson/issues/1700
#pragma GCC diagnostic push
#if defined(__GNUC__) && __GNUC__ >= 8
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#endif
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#include <rapidjson/document.h>
#pragma GCC diagnostic pop
#endif  // _WIN32

#include <rapidjson/allocators.h>  // CrtAllocator (default) for Writer instantiation
#include <rapidjson/encodings.h>  // UTF8 (default) for Writer instantiation
#include <rapidjson/error/en.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/rapidjson.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include <string>
#include <vector>

// This header can be used both within Triton server and externally
// (i.e. in source that interacts only via TRITONSERVER or
// TRITONBACKEND API). Status is handled differently in these cases so
// the following macros must be defined before including this
// header. As an example the defines are shown here as returned by the
// TRITONSERVER API.
//
//   #define TRITONJSON_STATUSTYPE TRITONSERVER_Error*
//   #define TRITONJSON_STATUSRETURN(M)
//        return TRITONSERVER_ErrorNew(TRITONSERVER_ERROR_INTERNAL, (M).c_str())
//   #define TRITONJSON_STATUSSUCCESS nullptr

namespace triton { namespace common {

template <typename StatusType>
class TritonJsonImpl;

//
// RapidJSON base allocator of TritonJson documents. It provides the memory
// pool chunks of a document and the stacks used while parsing. It is
// rapidjson::CrtAllocator, except that while a TritonJson
// Value::ParseWithMemoryLimit() runs on a thread, the bytes allocated on
// that thread are counted and the parse is stopped before the count goes
// over the limit. A parse frees nothing before it ends, so the count is the
// most memory the parse holds at any one time.
//
class TritonJsonAllocator : public rapidjson::CrtAllocator {
 public:
  void* Malloc(const size_t size)
  {
    Count(size);
    return CrtAllocator::Malloc(size);
  }

  void* Realloc(
      void* original_ptr, const size_t original_size, const size_t new_size)
  {
    if (new_size > original_size) {
      Count(new_size - original_size);
    }
    return CrtAllocator::Realloc(original_ptr, original_size, new_size);
  }

 private:
  template <typename StatusType>
  friend class TritonJsonImpl;

  // Thrown to stop a parse that would go over its memory limit.
  struct LimitExceeded {};

  // Counts the memory allocated on this thread against 'max_bytes' for as
  // long as it exists.
  class LimitScope {
   public:
    explicit LimitScope(const size_t max_bytes)
        : remaining_bytes_(max_bytes), previous_(RemainingBytes())
    {
      RemainingBytes() = &remaining_bytes_;
    }
    ~LimitScope() { RemainingBytes() = previous_; }
    LimitScope(const LimitScope&) = delete;
    LimitScope& operator=(const LimitScope&) = delete;

   private:
    size_t remaining_bytes_;
    size_t* const previous_;
  };

  static void Count(const size_t size)
  {
    size_t* remaining_bytes = RemainingBytes();
    if (RAPIDJSON_UNLIKELY(remaining_bytes != nullptr)) {
      if (size > *remaining_bytes) {
        throw LimitExceeded();
      }
      *remaining_bytes -= size;
    }
  }

  // Bytes left under the limit of the parse running on this thread, or
  // nullptr if no parse with a limit is running on it.
  static size_t*& RemainingBytes()
  {
    static thread_local size_t* remaining_bytes = nullptr;
    return remaining_bytes;
  }
};

//
// A JSON parser/writer. Currently based on rapidjson but the intent
// is to provide an abstraction for JSON functions that make it easy
// to substitute a different JSON parser. Specifically for rapidjson
// the class is also designed to provide safe access and error
// reporting to avoid the cases where rapidjson would just abort the
// entire application (!).
//
template <typename StatusType>
class TritonJsonImpl {
 public:
  class Value;
  enum class ValueType {
    OBJECT = rapidjson::kObjectType,
    ARRAY = rapidjson::kArrayType,
  };

  //
  // Buffer used when writing JSON representation.
  //
  class WriteBuffer {
   public:
    // Get buffer base address.
    const char* Base() const { return buffer_.c_str(); }

    // Get a reference to the buffer itself. Useful to efficiently
    // move the contents out of the buffer.
    std::string& MutableContents() { return buffer_; }

    // Immutable contents.
    const std::string& Contents() const { return buffer_; }

    // Interface required by rapidjson::Writer
    typedef char Ch;
    void Put(char c) { buffer_.push_back(c); }
    void Clear() { buffer_.clear(); }
    void Flush() { return; }
    size_t Size() const { return buffer_.size(); }

   private:
    std::string buffer_;
  };

  //
  // Utility to serialize input string
  // as a JSON string value

  static std::string SerializeString(const std::string& input)
  {
    WriteBuffer writebuffer;
    const unsigned int writeFlags = rapidjson::kWriteNanAndInfFlag;
    // Provide default template arguments to pass writeFlags
    rapidjson::Writer<
        WriteBuffer, rapidjson::UTF8<>, rapidjson::UTF8<>,
        rapidjson::CrtAllocator, writeFlags>
        writer(writebuffer);
    if (RAPIDJSON_UNLIKELY(!writer.String(input.c_str()))) {
      return "Error Serializing String";
    }
    return writebuffer.Contents();
  }

 private:
  // RapidJSON types of TritonJson documents. Their memory comes from
  // TritonJsonAllocator, so that Value::ParseWithMemoryLimit() can limit it.
  using RapidJsonAllocator =
      rapidjson::MemoryPoolAllocator<TritonJsonAllocator>;
  using RapidJsonDocument = rapidjson::GenericDocument<
      rapidjson::UTF8<>, RapidJsonAllocator, TritonJsonAllocator>;
  using RapidJsonValue = RapidJsonDocument::ValueType;

 public:
  //
  // Value representing the entire document or an element within a
  // document.
  //
  class Value {
   public:
    // Empty value. Will become a top-level Document value if
    // initialized by parsing or a non-top-level value if initialized
    // any other way.
    explicit Value() : value_(nullptr), allocator_(nullptr) {}

    // Construct a top-level JSON document.
    explicit Value(const ValueType type)
        : document_(static_cast<rapidjson::Type>(type)), value_(nullptr),
          allocator_(&document_.GetAllocator())
    {
    }

    // Construct a non-top-level JSON value in a 'document'.
    explicit Value(TritonJsonImpl::Value& document, const ValueType type)
    {
      allocator_ = &document.document_.GetAllocator();
      value_ = new (allocator_->Malloc(sizeof(RapidJsonValue)))
          RapidJsonValue(static_cast<rapidjson::Type>(type));
    }

    // Move constructor.
    explicit Value(Value&& other) { *this = std::move(other); }

    // Move assignment operator.
    Value& operator=(Value&& other)
    {
      document_ = std::move(other.document_);
      value_ = other.value_;
      allocator_ = other.allocator_;
      other.value_ = nullptr;
      other.allocator_ = nullptr;
      return *this;
    }

    // Parse JSON into document. Can only be called on top-level
    // document value, otherwise error is returned.
    StatusType Parse(const char* base, const size_t size)
    {
      if (value_ != nullptr) {
        TRITONJSON_STATUSRETURN(
            std::string("JSON parsing only available for top-level document"));
      }
      // Use iterative parsing so deeply nested JSON does not consume call
      // stack.
      const unsigned int parseFlags =
          rapidjson::kParseNanAndInfFlag | rapidjson::kParseIterativeFlag;
      document_.Parse<parseFlags>(base, size);
      if (document_.HasParseError()) {
        TRITONJSON_STATUSRETURN(std::string(
            "failed to parse the request JSON buffer: " +
            std::string(GetParseError_En(document_.GetParseError())) + " at " +
            std::to_string(document_.GetErrorOffset())));
      }
      allocator_ = &document_.GetAllocator();
      return TRITONJSON_STATUSSUCCESS;
    }

    // \see Parse(const char* base, const size_t size)
    StatusType Parse(const std::string& json)
    {
      return Parse(json.data(), json.size());
    }

    // Parse JSON into document like Parse(base, size), but stop the parse
    // if it would use more than 'max_memory_bytes' bytes of memory. All the
    // memory the parse allocates is counted: the document, and the stacks
    // that hold the elements of an array or object until it ends and a
    // string until it is complete. So a parse needs more memory than the
    // parsed document keeps, and a document with a non-empty array or
    // object needs at least one 64 KiB memory pool chunk. Memory the
    // document already holds and changes made to it after the parse are not
    // counted.
    //
    // If the parse is stopped, an error is returned and the document is
    // left empty, so values taken from it before must not be used.
    // 'limit_exceeded' may be nullptr. Otherwise it is set to true if the
    // parse is stopped and to false in every other case, including the
    // errors that Parse(base, size) returns.
    StatusType ParseWithMemoryLimit(
        const char* base, const size_t size, const size_t max_memory_bytes,
        bool* limit_exceeded)
    {
      if (limit_exceeded != nullptr) {
        *limit_exceeded = false;
      }
      if (value_ != nullptr) {
        TRITONJSON_STATUSRETURN(
            std::string("JSON parsing only available for top-level document"));
      }
      // Use iterative parsing so deeply nested JSON does not consume call
      // stack.
      const unsigned int parseFlags =
          rapidjson::kParseNanAndInfFlag | rapidjson::kParseIterativeFlag;
      bool stopped = false;
      try {
        // Only the parse itself runs under the limit.
        TritonJsonAllocator::LimitScope limit(max_memory_bytes);
        document_.Parse<parseFlags>(base, size);
      }
      catch (const TritonJsonAllocator::LimitExceeded&) {
        stopped = true;
      }
      if (stopped) {
        // Free the partly parsed document.
        document_.SetNull();
        document_.GetAllocator().Clear();
        if (limit_exceeded != nullptr) {
          *limit_exceeded = true;
        }
        TRITONJSON_STATUSRETURN(
            std::string(
                "failed to parse the request JSON buffer: it needs more "
                "than ") +
            std::to_string(max_memory_bytes) + " bytes of memory");
      }
      if (document_.HasParseError()) {
        TRITONJSON_STATUSRETURN(std::string(
            "failed to parse the request JSON buffer: " +
            std::string(GetParseError_En(document_.GetParseError())) + " at " +
            std::to_string(document_.GetErrorOffset())));
      }
      allocator_ = &document_.GetAllocator();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Write JSON representation into a 'buffer' in a compact
    // format. Can only be called for a top-level document value,
    // otherwise error is returned.
    StatusType Write(WriteBuffer* buffer) const
    {
      if (value_ != nullptr) {
        TRITONJSON_STATUSRETURN(
            std::string("JSON writing only available for top-level document"));
      }
      const unsigned int writeFlags = rapidjson::kWriteNanAndInfFlag;
      // Provide default template arguments to pass writeFlags
      rapidjson::Writer<
          WriteBuffer, rapidjson::UTF8<>, rapidjson::UTF8<>,
          rapidjson::CrtAllocator, writeFlags>
          writer(*buffer);
      if (!document_.Accept(writer)) {
        TRITONJSON_STATUSRETURN(
            std::string("Failed to accept document, invalid JSON."));
      }
      return TRITONJSON_STATUSSUCCESS;
    }

    // Write JSON representation into a 'buffer' in an easy-to-read
    // format. Can only be called for a top-level document value,
    // otherwise error is returned.
    StatusType PrettyWrite(WriteBuffer* buffer) const
    {
      if (value_ != nullptr) {
        TRITONJSON_STATUSRETURN(
            std::string("JSON writing only available for top-level document"));
      }

      // Can't pass writeFlags with latest release v1.1.0 of rapidjson-dev.
      // We would need to build rapidjson from source to capture latest fixes.
      // See this issue:
      // https://github.com/Tencent/rapidjson/issues/905#issuecomment-370981353
      // PrettyWrite is only used for displaying model configs currently, so
      // this should not be an issue.
      rapidjson::PrettyWriter<WriteBuffer> writer(*buffer);
      if (!document_.Accept(writer)) {
        TRITONJSON_STATUSRETURN(
            std::string("Failed to accept document, invalid JSON."));
      }
      return TRITONJSON_STATUSSUCCESS;
    }

    // Swap a value with another.
    StatusType Swap(TritonJsonImpl::Value& other)
    {
      RapidJsonValue& value = AsMutableValue();
      value.Swap(other.AsMutableValue());
      return TRITONJSON_STATUSSUCCESS;
    }

    // Set/overwrite a boolean in a value. This changes the
    // type of the value to boolean.
    StatusType SetBool(const bool value)
    {
      RapidJsonValue& v = AsMutableValue();
      v.SetBool(value);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Set/overwrite a signed integer in a value. This changes the
    // type of the value to signed int.
    StatusType SetInt(const int64_t value)
    {
      RapidJsonValue& v = AsMutableValue();
      v.SetInt64(value);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Set/overwrite an unsigned integer in a value. This changes the
    // type of the value to unsigned int.
    StatusType SetUInt(const uint64_t value)
    {
      RapidJsonValue& v = AsMutableValue();
      v.SetUint64(value);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Set/overwrite a double in a value. This changes the
    // type of the value to double.
    StatusType SetDouble(const double value)
    {
      RapidJsonValue& v = AsMutableValue();
      v.SetDouble(value);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Set/overwrite a string in a value. This changes the
    // type of the value to string
    StatusType SetString(const std::string& value)
    {
      RapidJsonValue& v = AsMutableValue();
      v.SetString(value.c_str(), value.length(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Set/overwrite a string member with provided name and value in this object
    StatusType SetStringObject(const char* name, const std::string& value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to add/replace JSON member '") + name +
            "' to non-object");
      }
      auto itr = object.FindMember(name);
      if (itr == object.MemberEnd()) {
        AddString(name, value);
      } else {
        object.RemoveMember(itr);
        object.AddMember(
            RapidJsonValue(rapidjson::StringRef(name)).Move(),
            RapidJsonValue(value.c_str(), value.size(), *allocator_),
            *allocator_);
      }

      return TRITONJSON_STATUSSUCCESS;
    }

    // Add an array or object as a new member to this value. 'value'
    // is moved into this value and so on return 'value' should not be
    // used. It is assumed that 'name' can be used by reference, it is
    // the caller's responsibility to make sure the lifetime of 'name'
    // extends at least as long as the object.
    StatusType Add(const char* name, TritonJsonImpl::Value&& value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to add JSON member '") + name +
            "' to non-object");
      }
      if (value.value_ == nullptr) {
        RapidJsonValue v2;
        v2.CopyFrom(value.document_, *allocator_);
        object.AddMember(
            RapidJsonValue(rapidjson::StringRef(name)).Move(), v2.Move(),
            *allocator_);
      } else {
        object.AddMember(
            RapidJsonValue(rapidjson::StringRef(name)).Move(),
            value.value_->Move(), *allocator_);
      }
      value.Release();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Add a copy of a string as a new member to this value. It is
    // assumed that 'name' can be used by reference, it is the
    // caller's responsibility to make sure the lifetime of 'name'
    // extends at least as long as the object.
    StatusType AddString(const char* name, const std::string& value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to add JSON member '") + name +
            "' to non-object");
      }
      object.AddMember(
          RapidJsonValue(rapidjson::StringRef(name)).Move(),
          RapidJsonValue(value.c_str(), value.size(), *allocator_).Move(),
          *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Add a copy of a explicit-length string as a new member to this
    // value. It is assumed that 'name' can be used by reference, it
    // is the caller's responsibility to make sure the lifetime of
    // 'name' extends at least as long as the object.
    StatusType AddString(const char* name, const char* value, const size_t len)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to add JSON member '") + name +
            "' to non-object");
      }
      object.AddMember(
          RapidJsonValue(rapidjson::StringRef(name)).Move(),
          RapidJsonValue(value, len, *allocator_).Move(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Add a reference to a string as a new member to this value. It
    // is assumed that 'name' and 'value' can be used by reference, it
    // is the caller's responsibility to make sure the lifetime of
    // 'name' and 'value' extend at least as long as the object.
    StatusType AddStringRef(const char* name, const char* value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to add JSON member '") + name +
            "' to non-object");
      }
      object.AddMember(
          RapidJsonValue(rapidjson::StringRef(name)).Move(),
          rapidjson::StringRef(value), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Add a reference to a explicit-length string as a new member to
    // this value. It is assumed that 'name' and 'value' can be used
    // by reference, it is the caller's responsibility to make sure
    // the lifetime of 'name' and 'value' extend at least as long as
    // the object.
    StatusType AddStringRef(
        const char* name, const char* value, const size_t len)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to add JSON member '") + name +
            "' to non-object");
      }
      object.AddMember(
          RapidJsonValue(rapidjson::StringRef(name)).Move(),
          rapidjson::StringRef(value, len), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Add a boolean new member to this value. It is assumed that
    // 'name' can be used by reference, it is the caller's
    // responsibility to make sure the lifetime of 'name' extends at
    // least as long as the object.
    StatusType AddBool(const char* name, const bool value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to add JSON member '") + name +
            "' to non-object");
      }
      object.AddMember(
          RapidJsonValue(rapidjson::StringRef(name)).Move(),
          RapidJsonValue(value).Move(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Add a signed integer as a new member to this value. It is
    // assumed that 'name' can be used by reference, it is the
    // caller's responsibility to make sure the lifetime of 'name'
    // extends at least as long as the object.
    StatusType AddInt(const char* name, const int64_t value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to add JSON member '") + name +
            "' to non-object");
      }
      object.AddMember(
          RapidJsonValue(rapidjson::StringRef(name)).Move(),
          RapidJsonValue(value).Move(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Add an unsigned integer as a new member to this value. It is
    // assumed that 'name' can be used by reference, it is the
    // caller's responsibility to make sure the lifetime of 'name'
    // extends at least as long as the object.
    StatusType AddUInt(const char* name, const uint64_t value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to add JSON member '") + name +
            "' to non-object");
      }
      object.AddMember(
          RapidJsonValue(rapidjson::StringRef(name)).Move(),
          RapidJsonValue(value).Move(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Add a double as a new member to this value. It is assumed that
    // 'name' can be used by reference, it is the caller's
    // responsibility to make sure the lifetime of 'name' extends at
    // least as long as the object.
    StatusType AddDouble(const char* name, const double value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to add JSON member '") + name +
            "' to non-object");
      }
      object.AddMember(
          RapidJsonValue(rapidjson::StringRef(name)).Move(),
          RapidJsonValue(value).Move(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Append an array or object to this value, which must be an
    // array. 'value' is moved into this value and so on return
    // 'value' should not be used.
    StatusType Append(TritonJsonImpl::Value&& value)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to append JSON member to non-array"));
      }
      if (value.value_ == nullptr) {
        RapidJsonValue v2;
        v2.CopyFrom(value.document_, *allocator_);
        array.PushBack(v2.Move(), *allocator_);
      } else {
        array.PushBack(value.value_->Move(), *allocator_);
      }

      value.Release();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Append a copy of a string to this value, which must be an
    // array.
    StatusType AppendString(const std::string& value)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to append JSON member to non-array"));
      }
      array.PushBack(
          RapidJsonValue(value.c_str(), value.size(), *allocator_).Move(),
          *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Append a copy of an explicit-length string to this value, which
    // must be an array.
    StatusType AppendString(const char* value, const size_t len)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to append JSON member to non-array"));
      }
      array.PushBack(
          RapidJsonValue(value, len, *allocator_).Move(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Append a reference to a string to this value, which must be an
    // array. It is assumed that 'value' can be used by reference, it
    // is the caller's responsibility to make sure the lifetime of
    // 'value' extends at least as long as the object.
    StatusType AppendStringRef(const char* value)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to append JSON member to non-array"));
      }
      array.PushBack(rapidjson::StringRef(value), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Append a reference to a explicit-length string to this value,
    // which must be an array. It is assumed that 'value' can be used
    // by reference, it is the caller's responsibility to make sure
    // the lifetime of 'value' extends at least as long as the object.
    StatusType AppendStringRef(const char* value, const size_t len)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to append JSON member to non-array"));
      }
      array.PushBack(rapidjson::StringRef(value, len), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Append a boolean to this value, which must be an array.
    StatusType AppendBool(const bool value)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to append JSON member to non-array"));
      }

      array.PushBack(RapidJsonValue(value).Move(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Append a signed integer to this value, which must be an array.
    StatusType AppendInt(const int64_t value)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to append JSON member to non-array"));
      }

      array.PushBack(RapidJsonValue(value).Move(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Append an unsigned integer to this value, which must be an
    // array.
    StatusType AppendUInt(const uint64_t value)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to append JSON member to non-array"));
      }

      array.PushBack(RapidJsonValue(value).Move(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Append a double to this value, which must be an array.
    StatusType AppendDouble(const double value)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to append JSON member to non-array"));
      }

      array.PushBack(RapidJsonValue(value).Move(), *allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Remove member from this object
    StatusType Remove(const char* name)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to remove JSON member '") + name +
            "' to non-object");
      }
      auto itr = object.FindMember(name);
      if (itr != object.MemberEnd()) {
        object.RemoveMember(itr);
      }  // else report success

      return TRITONJSON_STATUSSUCCESS;
    }

    // Check if this value is of the specified type. Return appropriate
    // error if not.
    StatusType AssertType(TritonJsonImpl::ValueType type) const
    {
      if (static_cast<rapidjson::Type>(type) != AsValue().GetType()) {
        TRITONJSON_STATUSRETURN(std::string("unexpected type"));
      }
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get the size of an array. If called on non-array returns zero.
    size_t ArraySize() const
    {
      const RapidJsonValue& array = AsValue();
      if (!array.IsArray()) {
        return 0;
      }
      return array.GetArray().Size();
    }

    // Return the specified index contained in this array.
    StatusType At(const size_t idx, TritonJsonImpl::Value* value = nullptr)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray() || (idx >= array.GetArray().Size())) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing array index '") +
            std::to_string(idx) + "'");
      }
      *value = TritonJsonImpl::Value(array[idx], allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get the names of all members in an object.  Error if value is
    // not an object.
    StatusType Members(std::vector<std::string>* names) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to get members for non-object"));
      }
      for (const auto& m : object.GetObject()) {
        names->push_back(m.name.GetString());
      }
      return TRITONJSON_STATUSSUCCESS;
    }

    // Return true if this value is an object and the named member is
    // contained in this object.
    bool Find(const char* name) const
    {
      const RapidJsonValue& object = AsValue();
      return object.IsObject() && object.HasMember(name);
    }

    // Return true if this value is an object and the named member is
    // contained in this object. Return the member in 'value'.
    bool Find(const char* name, TritonJsonImpl::Value* value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (object.IsObject() && object.HasMember(name)) {
        if (value != nullptr) {
          *value = TritonJsonImpl::Value(object[name], allocator_);
        }
        return true;
      }

      return false;
    }

    // Whether the object is null value. Note that false will also be returned
    // if the object is not a JSON value.
    bool IsNull() const { return ((value_ != nullptr) && value_->IsNull()); }

    // Return true if the object is an object and it has no members;
    // false otherwise.
    bool IsEmpty() const
    {
      const RapidJsonValue& object = AsValue();
      if (object.IsObject() && object.MemberCount() == 0) {
        return true;
      }
      return false;
    }

    // Get value as a string. The string may contain null or other
    // special characters and so 'len' must be used to determine length.
    // Error if value is not a string.
    StatusType AsString(const char** value, size_t* len) const
    {
      if ((value_ == nullptr) || !value_->IsString()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-string as string"));
      }
      *value = value_->GetString();
      *len = value_->GetStringLength();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get value as a string. The string may contain null or other
    // special characters.  Error if value is not a string.
    StatusType AsString(std::string* str) const
    {
      if ((value_ == nullptr) || !value_->IsString()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-string as string"));
      }
      str->assign(value_->GetString(), value_->GetStringLength());
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get value as a boolean. Error if value is not a boolean.
    StatusType AsBool(bool* value) const
    {
      if ((value_ == nullptr) || !value_->IsBool()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-boolean as boolean"));
      }
      *value = value_->GetBool();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get value as a signed integer. Error if value is not a signed
    // integer.
    StatusType AsInt(int64_t* value) const
    {
      if ((value_ == nullptr) || !value_->IsInt64()) {
        TRITONJSON_STATUSRETURN(std::string(
            "attempt to access JSON non-signed-integer as signed-integer"));
      }
      *value = value_->GetInt64();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get value as an unsigned integer. Error if value is not an
    // unsigned integer.
    StatusType AsUInt(uint64_t* value) const
    {
      if ((value_ == nullptr) || !value_->IsUint64()) {
        TRITONJSON_STATUSRETURN(std::string(
            "attempt to access JSON non-unsigned-integer as unsigned-integer"));
      }
      *value = value_->GetUint64();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get value as a double. Error if value is not a double.
    StatusType AsDouble(double* value) const
    {
      if ((value_ == nullptr) || !value_->IsNumber()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-number as double"));
      }
      *value = value_->GetDouble();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get named array member contained in this object.
    StatusType MemberAsArray(const char* name, TritonJsonImpl::Value* value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing object member '") +
            name + "'");
      }
      auto& v = object[name];
      if (!v.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-array as array"));
      }
      *value = TritonJsonImpl::Value(v, allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get named object member contained in this object.
    StatusType MemberAsObject(const char* name, TritonJsonImpl::Value* value)
    {
      RapidJsonValue& object = AsMutableValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing object member '") +
            name + "'");
      }
      auto& v = object[name];
      if (!v.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-object as object"));
      }
      *value = TritonJsonImpl::Value(v, allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get object member as a string. The string may contain null or other
    // special characters and so 'len' must be used to determine length.
    // Error if this is not an object or if the member is not a string.
    StatusType MemberAsString(
        const char* name, const char** value, size_t* len) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing object member '") +
            name + "'");
      }
      const auto& v = object[name];
      if (!v.IsString()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-string as string"));
      }
      *value = v.GetString();
      *len = v.GetStringLength();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get object member as a string. The string may contain null or
    // other special characters.  Error if this is not an object or if
    // the member is not a string.
    StatusType MemberAsString(const char* name, std::string* str) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing object member '") +
            name + "'");
      }
      const auto& v = object[name];
      if (!v.IsString()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-string as string"));
      }
      str->assign(v.GetString(), v.GetStringLength());
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get object member as a boolean.  Error if this is not an object
    // or if the member is not a boolean.
    StatusType MemberAsBool(const char* name, bool* value) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing object member '") +
            name + "'");
      }
      const auto& v = object[name];
      if (!v.IsBool()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-boolean as boolean"));
      }
      *value = v.GetBool();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get object member as a signed integer.  Error if this is not an object
    // or if the member is not a signed integer.
    StatusType MemberAsInt(const char* name, int64_t* value) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing object member '") +
            name + "'");
      }
      const auto& v = object[name];
      if (!v.IsInt64()) {
        TRITONJSON_STATUSRETURN(std::string(
            "attempt to access JSON non-signed-integer as signed-integer"));
      }
      *value = v.GetInt64();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get object member as an unsigned integer.  Error if this is not an object
    // or if the member is not an unsigned integer.
    StatusType MemberAsUInt(const char* name, uint64_t* value) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing object member '") +
            name + "'");
      }
      const auto& v = object[name];
      if (!v.IsUint64()) {
        TRITONJSON_STATUSRETURN(std::string(
            "attempt to access JSON non-unsigned-integer as unsigned-integer"));
      }
      *value = v.GetUint64();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get object member as a double.  Error if this is not an object
    // or if the member is not a double.
    StatusType MemberAsDouble(const char* name, double* value) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing object member '") +
            name + "'");
      }
      const auto& v = object[name];
      if (!v.IsNumber()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-number as double"));
      }
      *value = v.GetDouble();
      return TRITONJSON_STATUSSUCCESS;
    }

    bool MemberIsArray(const char* name) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        return false;
      }
      const auto& v = object[name];
      return v.IsArray();
    }

    bool MemberIsArray(const std::string& name) const
    {
      return MemberIsArray(name.c_str());
    }

    bool MemberIsNull(const char* name) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        return false;
      }
      const auto& v = object[name];
      return v.IsNull();
    }

    bool MemberIsNull(const std::string& name) const
    {
      return MemberIsNull(name.c_str());
    }

    bool MemberIsObject(const char* name) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject() || !object.HasMember(name))
        return false;
      const auto& v = object[name];
      return v.IsObject();
    }

    bool MemberIsObject(const std::string& name) const
    {
      return MemberIsObject(name.c_str());
    }

    bool MemberIsString(const char* name) const
    {
      const RapidJsonValue& object = AsValue();
      if (!object.IsObject() || !object.HasMember(name)) {
        return false;
      }
      const auto& v = object[name];
      return v.IsString();
    }

    bool MemberIsString(const std::string& name) const
    {
      return MemberIsString(name.c_str());
    }

    bool IsString()
    {
      const RapidJsonValue& object = AsValue();
      return object.IsString();
    }

    bool IsArray()
    {
      const RapidJsonValue& object = AsValue();
      return object.IsArray();
    }

    bool IsObject()
    {
      const RapidJsonValue& object = AsValue();
      return object.IsObject();
    }

    bool IsInt()
    {
      const RapidJsonValue& object = AsValue();
      return object.IsInt64();
    }

    bool IsBool()
    {
      const RapidJsonValue& object = AsValue();
      return object.IsBool();
    }

    bool IsNumber()
    {
      const RapidJsonValue& object = AsValue();
      return object.IsNumber();
    }

    // Get array element at a given index within this array.
    StatusType IndexAsArray(const size_t idx, TritonJsonImpl::Value* value)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray() || (idx >= array.GetArray().Size())) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing array index '") +
            std::to_string(idx) + "'");
      }
      auto& v = array[idx];
      if (!v.IsArray()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-array as array"));
      }
      *value = TritonJsonImpl::Value(v, allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get object element at a given index within this array.
    StatusType IndexAsObject(const size_t idx, TritonJsonImpl::Value* value)
    {
      RapidJsonValue& array = AsMutableValue();
      if (!array.IsArray() || (idx >= array.GetArray().Size())) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing array index '") +
            std::to_string(idx) + "'");
      }
      auto& v = array[idx];
      if (!v.IsObject()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-object as object"));
      }
      *value = TritonJsonImpl::Value(v, allocator_);
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get array index as a string. The string may contain null or
    // other special characters and so 'len' must be used to determine
    // length.  Error if this is not an array or if the index element
    // is not a string.
    StatusType IndexAsString(
        const size_t idx, const char** value, size_t* len) const
    {
      const RapidJsonValue& array = AsValue();
      if (!array.IsArray() || (idx >= array.GetArray().Size())) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing array index '") +
            std::to_string(idx) + "'");
      }
      const auto& v = array[idx];
      if (!v.IsString()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-string as string"));
      }
      *value = v.GetString();
      *len = v.GetStringLength();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get array index as a string. The string may contain null or
    // other special characters.  Error if this is not an array or if
    // the index element is not a string.
    StatusType IndexAsString(const size_t idx, std::string* str) const
    {
      const RapidJsonValue& array = AsValue();
      if (!array.IsArray() || (idx >= array.GetArray().Size())) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing array index '") +
            std::to_string(idx) + "'");
      }
      const auto& v = array[idx];
      if (!v.IsString()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-string as string"));
      }
      str->assign(v.GetString(), v.GetStringLength());
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get array index as a boolean.  Error if this is not an array or
    // if the index element is not a boolean.
    StatusType IndexAsBool(const size_t idx, bool* value) const
    {
      const RapidJsonValue& array = AsValue();
      if (!array.IsArray() || (idx >= array.GetArray().Size())) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing array index '") +
            std::to_string(idx) + "'");
      }
      const auto& v = array[idx];
      if (!v.IsBool()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-boolean as boolean"));
      }
      *value = v.GetBool();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get array index as a signed integer.  Error if this is not an array or
    // if the index element is not a signed integer.
    StatusType IndexAsInt(const size_t idx, int64_t* value) const
    {
      const RapidJsonValue& array = AsValue();
      if (!array.IsArray() || (idx >= array.GetArray().Size())) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing array index '") +
            std::to_string(idx) + "'");
      }
      const auto& v = array[idx];
      if (!v.IsInt64()) {
        TRITONJSON_STATUSRETURN(std::string(
            "attempt to access JSON non-signed-integer as signed-integer"));
      }
      *value = v.GetInt64();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get array index as an unsigned integer.  Error if this is not an array or
    // if the index element is not an unsigned integer.
    StatusType IndexAsUInt(const size_t idx, uint64_t* value) const
    {
      const RapidJsonValue& array = AsValue();
      if (!array.IsArray() || (idx >= array.GetArray().Size())) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing array index '") +
            std::to_string(idx) + "'");
      }
      const auto& v = array[idx];
      if (!v.IsUint64()) {
        TRITONJSON_STATUSRETURN(std::string(
            "attempt to access JSON non-unsigned-integer as unsigned-integer"));
      }
      *value = v.GetUint64();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Get array index as a double.  Error if this is not an array or
    // if the index element is not a double.
    StatusType IndexAsDouble(const size_t idx, double* value) const
    {
      const RapidJsonValue& array = AsValue();
      if (!array.IsArray() || (idx >= array.GetArray().Size())) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access non-existing array index '") +
            std::to_string(idx) + "'");
      }
      const auto& v = array[idx];
      if (!v.IsNumber()) {
        TRITONJSON_STATUSRETURN(
            std::string("attempt to access JSON non-number as double"));
      }
      *value = v.GetDouble();
      return TRITONJSON_STATUSSUCCESS;
    }

    // Release/clear a value.
    void Release()
    {
      if (value_ != nullptr) {
        allocator_->Free(value_);
      }
    }

   private:
    // Construct a non-top-level JSON value that references an
    // existing element in a document.
    explicit Value(RapidJsonValue& v, RapidJsonAllocator* allocator)
        : value_(&v), allocator_(allocator)
    {
    }

    // Return a value object that can be used for both a top-level
    // document as well as an element within a document.
    const RapidJsonValue& AsValue() const
    {
      if (value_ == nullptr) {
        return document_;
      }
      return *value_;
    }

    RapidJsonValue& AsMutableValue()
    {
      if (value_ == nullptr) {
        return document_;
      }
      return *value_;
    }

    // If this object a document or value. Based on this only one or
    // document_ or value_ is valid.
    RapidJsonDocument document_;
    RapidJsonValue* value_;
    RapidJsonAllocator* allocator_;
  };
};

using TritonJson = TritonJsonImpl<TRITONJSON_STATUSTYPE>;

}}  // namespace triton::common
