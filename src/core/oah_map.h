// Copyright 2024, DragonflyDB authors.  All rights reserved.
// See LICENSE for licensing terms.
//

#pragma once

#include <algorithm>
#include <bit>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/logging.h"
#include "core/oah_pair.h"
#include "core/oah_table.h"

namespace dfly {

// OAHMap - open-addressing hash map. Adds the map-specific insertion path (key + value with
// replace/exchange semantics) on top of OAHTable. Mirrors StringMap's surface.
class OAHMap : public OAHTable<OAHPair> {
 public:
  // Returns true if added, false if an existing field was updated.
  bool AddOrUpdate(std::string_view field, std::string_view value, uint32_t ttl_sec = UINT32_MAX,
                   bool keepttl = false);

  // Returns false (no update) if the field already exists.
  bool AddOrSkip(std::string_view field, std::string_view value, uint32_t ttl_sec = UINT32_MAX);

  // Like AddOrUpdate but on update returns the previous entry's TaggedPtr (caller must Destroy it);
  // returns 0 if a new field was added.
  TaggedPtr AddOrExchange(std::string_view field, std::string_view value,
                          uint32_t ttl_sec = UINT32_MAX, bool keepttl = false);

  std::optional<std::string_view> GetValue(std::string_view field);

  // Removes `field` and returns its blob TaggedPtr (caller owns it), or 0 if absent.
  TaggedPtr Extract(std::string_view field);

  // O(n): selects up to `count` unique key/value pairs. Mirrors StringMap::RandomPairsUnique.
  void RandomPairsUnique(unsigned count, std::vector<std::string>& keys,
                         std::vector<std::string>& vals, bool with_value);

 private:
  uint32_t ComputeTtl(std::string_view field, uint32_t ttl_sec, bool keepttl);

  // Map insertion core. On a live duplicate: replace=false destroys new_tp; replace=true swaps it
  // in, returning the old TaggedPtr via *old_out (or destroying it when null). Returns true only on
  // a fresh insert.
  bool AddPairImpl(std::string_view field, TaggedPtr new_tp, bool replace, TaggedPtr* old_out);
};

inline bool OAHMap::AddPairImpl(std::string_view field, TaggedPtr new_tp, bool replace,
                                TaggedPtr* old_out) {
  if (size_ >= entries_.size()) [[unlikely]] {
    Reserve(BucketCount() * 2);
  }
  DCHECK_GE(Capacity(), kDisplacementSize);

  uint64_t hash = Hash(field);
  auto bucket_id = BucketId(hash, capacity_log_);
  PREFETCH_READ(entries_.data() + bucket_id);

  const uint64_t ext_hash = CalcExtHash(hash, capacity_log_);
  const uint64_t shifted_ext_hash = ext_hash << OAHPair::kExtHashShift;
  OAHPair(new_tp).SetShiftedExtHash(shifted_ext_hash);
  const size_t entry_alloc_size = OAHPair(new_tp).AllocSize();

  const uint32_t ext_bid = GetExtensionPoint(bucket_id);
  PREFETCH_READ(At(ext_bid).Raw());

  const LaneMasks masks = ProbeWindowShifted(&entries_[bucket_id], shifted_ext_hash);

  TaggedPtr* matched = nullptr;
  TaggedPtr* base = entries_.data();
  for (uint32_t cand_bits = masks.candidates; cand_bits; cand_bits &= cand_bits - 1) {
    TaggedPtr* cell = &base[bucket_id + std::countr_zero(cand_bits)];
    if (OAHPair(*cell).Key() == field) {
      matched = cell;
      break;
    }
  }
  if (!matched && At(ext_bid).IsVector())
    matched = ProbeExtensionVector(ext_bid, field, ext_hash);

  if (matched) {
    OAHPair dup(*matched);
    ExpireIfNeeded(dup);
    if (!dup.Empty()) {
      if (!replace) {
        OAHPair::Destroy(new_tp);
        return false;
      }
      obj_alloc_used_ -= dup.AllocSize();
      TaggedPtr old_tp = dup.Release();
      if (old_out)
        *old_out = old_tp;
      else
        OAHPair::Destroy(old_tp);
      obj_alloc_used_ += entry_alloc_size;
      *matched = new_tp;
      return false;  // updated, not newly added
    }
    // Reuse the just-reaped expired cell in place.
    obj_alloc_used_ += entry_alloc_size;
    ++size_;
    *matched = new_tp;
    return true;
  }

  obj_alloc_used_ += entry_alloc_size;
  ++size_;
  if (masks.empties) {
    At(bucket_id + std::countr_zero(masks.empties)).Assign(new_tp);
  } else {
    ptr_vectors_alloc_used_ += At(ext_bid).InsertNonEmpty(new_tp);  // window full
  }
  return true;
}

inline uint32_t OAHMap::ComputeTtl(std::string_view field, uint32_t ttl_sec, bool keepttl) {
  if (keepttl) {
    auto it = Find(field);
    if (it != end() && it.HasExpiry() && it.ExpiryTime() > time_now_)
      return it.ExpiryTime() - time_now_;
  }
  return ttl_sec;
}

inline bool OAHMap::AddOrUpdate(std::string_view field, std::string_view value, uint32_t ttl_sec,
                                bool keepttl) {
  const uint32_t ttl = ComputeTtl(field, ttl_sec, keepttl);
  TaggedPtr new_tp = OAHPair::Create(field, value, EntryTTL(ttl));
  if (ttl != UINT32_MAX)
    expiration_used_ = true;
  return AddPairImpl(field, new_tp, /*replace=*/true, nullptr);
}

inline bool OAHMap::AddOrSkip(std::string_view field, std::string_view value, uint32_t ttl_sec) {
  TaggedPtr new_tp = OAHPair::Create(field, value, EntryTTL(ttl_sec));
  if (ttl_sec != UINT32_MAX)
    expiration_used_ = true;
  return AddPairImpl(field, new_tp, /*replace=*/false, nullptr);
}

inline TaggedPtr OAHMap::AddOrExchange(std::string_view field, std::string_view value,
                                       uint32_t ttl_sec, bool keepttl) {
  const uint32_t ttl = ComputeTtl(field, ttl_sec, keepttl);
  TaggedPtr new_tp = OAHPair::Create(field, value, EntryTTL(ttl));
  if (ttl != UINT32_MAX)
    expiration_used_ = true;
  TaggedPtr old_tp = 0;
  AddPairImpl(field, new_tp, /*replace=*/true, &old_tp);
  return old_tp;
}

inline std::optional<std::string_view> OAHMap::GetValue(std::string_view field) {
  auto it = Find(field);
  if (it == end())
    return std::nullopt;
  return (*it).Value();
}

inline TaggedPtr OAHMap::Extract(std::string_view field) {
  if (entries_.empty())
    return 0;
  const uint64_t hash = Hash(field);
  const uint32_t bid = BucketId(hash, capacity_log_);
  const uint64_t ext_hash = CalcExtHash(hash, capacity_log_);
  const LaneMasks masks = ProbeWindow(&entries_[bid], ext_hash);

  TaggedPtr* matched = nullptr;
  TaggedPtr* base = entries_.data();
  for (uint32_t cand_bits = masks.candidates; cand_bits; cand_bits &= cand_bits - 1) {
    TaggedPtr* cell = &base[bid + std::countr_zero(cand_bits)];
    if (OAHPair(*cell).Key() == field) {
      matched = cell;
      break;
    }
  }
  const uint32_t ext_bid = GetExtensionPoint(bid);
  bool in_vector = false;
  if (!matched && At(ext_bid).IsVector()) {
    matched = ProbeExtensionVector(ext_bid, field, ext_hash);
    in_vector = matched != nullptr;
  }
  if (!matched)
    return 0;

  OAHPair victim(*matched);
  const bool expired = IsExpired(victim);
  --size_;
  obj_alloc_used_ -= victim.AllocSize();
  TaggedPtr blob = victim.Release();

  if (in_vector) {  // reclaim the vector if the extract emptied it
    OAHPtr<OAHPair> bucket = At(ext_bid);
    auto vec = bucket.AsVector();
    if (vec.Empty()) {
      ptr_vectors_alloc_used_ -= vec.AllocSize();
      bucket.Clear();
    }
  }

  if (expired) {  // already-expired target => reap and report absent (like Redis)
    OAHPair::Destroy(blob);
    return 0;
  }
  return blob;
}

inline void OAHMap::RandomPairsUnique(unsigned count, std::vector<std::string>& keys,
                                      std::vector<std::string>& vals, bool with_value) {
  // begin()/++ already skip (and reap) expired entries, so only live pairs are collected.
  std::vector<std::pair<std::string, std::string>> all;
  for (auto it = begin(), it_end = end(); it != it_end; ++it) {
    OAHPair e = *it;
    all.emplace_back(std::string(e.Key()), with_value ? std::string(e.Value()) : std::string());
  }
  static thread_local absl::InsecureBitGen rng;
  std::shuffle(all.begin(), all.end(), rng);
  const unsigned n = std::min<unsigned>(count, all.size());
  keys.reserve(keys.size() + n);
  if (with_value)
    vals.reserve(vals.size() + n);
  for (unsigned i = 0; i < n; ++i) {
    keys.push_back(std::move(all[i].first));
    if (with_value)
      vals.push_back(std::move(all[i].second));
  }
}

}  // namespace dfly
