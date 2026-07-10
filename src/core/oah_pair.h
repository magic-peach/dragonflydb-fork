// Copyright 2024, DragonflyDB authors.  All rights reserved.
// See LICENSE for licensing terms.
//

#pragma once

#include <sys/types.h>

#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

#include "core/oah_entry.h"

namespace dfly {

class PageUsage;

// oah_pair.h - a map member (key + value, plus expiry and cached hash), the map counterpart of
// OAHEntry. It shares OAHEntry's pointer-tag layout so the OAHTable SIMD probes stay
// entry-agnostic. Heap blob: [expiry?, key-descriptor, key, value-descriptor, value], each
// descriptor using OAHEntry's encoding (bit[7] RAW, bits[6:0] inline length, 127 escapes to a
// LEB128 length).
class OAHPair {
 public:
  using TaggedPtr = uint64_t;

  // The tag lives in the TaggedPtr (not the blob), so it must match OAHEntry's for shared probes.
  static constexpr size_t kExpiryBit = OAHEntry::kExpiryBit;
  static constexpr size_t kExtHashShift = OAHEntry::kExtHashShift;
  static constexpr uint32_t kExtHashSize = OAHEntry::kExtHashSize;
  static constexpr size_t kExtHashMask = OAHEntry::kExtHashMask;
  static constexpr size_t kExtHashShiftedMask = OAHEntry::kExtHashShiftedMask;
  static constexpr size_t kTagMask = OAHEntry::kTagMask;

  static constexpr uint8_t kRawEncoding = 0x80;
  static constexpr uint8_t kInlineLenMask = 0x7F;
  static constexpr uint8_t kLenEscape = 0x7F;  // inline length 127 => LEB128 length follows

  static TaggedPtr Create(std::string_view key, std::string_view value,
                          uint32_t expiry = UINT32_MAX);
  static void Destroy(TaggedPtr tagged_ptr);

  explicit OAHPair(TaggedPtr& slot) : slot_(&slot) {
  }
  OAHPair(const OAHPair&) = default;
  OAHPair& operator=(const OAHPair&) = default;

  bool Empty() const {
    return GetTaggedPtr() == 0;
  }
  operator bool() const {
    return !Empty();
  }

  size_t AllocSize() const {
    return zmalloc_usable_size(Raw());
  }

  std::string_view Key() const {
    const char* p = Raw() + GetExpirySize();
    uint32_t key_size = static_cast<uint8_t>(*p++) & kInlineLenMask;
    if (key_size == kLenEscape)
      p = LEB128Decode(p, &key_size);
    return {p, key_size};
  }

  std::string_view Value() const {
    return ValueFrom(KeyEnd());
  }

  std::pair<std::string_view, std::string_view> KeyValue() const {
    const char* val_desc = nullptr;
    std::string_view key = KeyInternal(&val_desc);
    return {key, ValueFrom(val_desc)};
  }

  bool HasExpiry() const {
    return (GetTaggedPtr() & kExpiryBit) != 0;
  }
  uint32_t GetExpiry() const;
  void SetExpiry(uint32_t at_sec);
  void ExpireIfNeeded(uint32_t time_now, uint32_t* set_size, size_t* alloc_used);

  uint64_t GetHash() const {
    return (GetTaggedPtr() & kExtHashShiftedMask) >> kExtHashShift;
  }
  void SetExtHash(uint64_t ext_hash);

  void SetShiftedExtHash(uint64_t shifted_ext_hash) {
    assert((shifted_ext_hash & ~kExtHashShiftedMask) == 0);
    SetTaggedPtr(GetTaggedPtr() | shifted_ext_hash);
  }

  ssize_t ReallocIfNeeded(PageUsage* page_usage, bool* realloced);

  char* Raw() const {
    return (char*)(GetTaggedPtr() & ~kTagMask);
  }

  TaggedPtr Release() {
    TaggedPtr res = GetTaggedPtr();
    SetTaggedPtr(0);
    return res;
  }

  OAHPair* operator->() {
    return this;
  }

 protected:
  static uint32_t LEB128Size(uint32_t value) {
    return (32 - __builtin_clz(value | 1) + 6) / 7;
  }
  static char* LEB128Encode(char* dst, uint32_t value) {
    for (; value >= 0x80; value >>= 7)
      *dst++ = static_cast<char>((value & 0x7F) | 0x80);
    *dst++ = static_cast<char>(value);
    return dst;
  }
  static const char* LEB128Decode(const char* src, uint32_t* value) {
    uint32_t result = 0;
    for (uint32_t shift = 0;; shift += 7) {
      uint8_t byte = static_cast<uint8_t>(*src++);
      result |= static_cast<uint32_t>(byte & 0x7F) << shift;
      if ((byte & 0x80) == 0)
        break;
    }
    *value = result;
    return src;
  }

  // Returns the key and, via out_val_desc, the pointer to the following value descriptor.
  std::string_view KeyInternal(const char** out_val_desc) const {
    const char* p = Raw() + GetExpirySize();
    uint32_t key_size = static_cast<uint8_t>(*p++) & kInlineLenMask;
    if (key_size == kLenEscape)
      p = LEB128Decode(p, &key_size);
    *out_val_desc = p + key_size;
    return {p, key_size};
  }

  const char* KeyEnd() const {
    const char* val_desc = nullptr;
    KeyInternal(&val_desc);
    return val_desc;
  }

  static std::string_view ValueFrom(const char* val_desc) {
    uint32_t val_size = static_cast<uint8_t>(*val_desc++) & kInlineLenMask;
    if (val_size == kLenEscape)
      val_desc = LEB128Decode(val_desc, &val_size);
    return {val_desc, val_size};
  }

  void SetExpiryBit(bool b);

  // Reallocates the blob with `expiry`, preserving key, value and stored ext-hash.
  void Rebuild(uint32_t expiry);

  std::uint32_t GetExpirySize() const {
    return HasExpiry() ? sizeof(std::uint32_t) : 0;
  }

  TaggedPtr GetTaggedPtr() const {
    return *slot_;
  }
  void SetTaggedPtr(TaggedPtr tagged_ptr) {
    *slot_ = tagged_ptr;
  }

  TaggedPtr* slot_;
};

}  // namespace dfly
