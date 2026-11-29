#include "donner/base/RcString.h"

#include <algorithm>
#include <cstring>
#include <memory>

namespace donner {

RcString::~RcString() = default;

RcString::RcString(std::string_view data) {
  initializeStorage(data);
}

RcString::RcString(const char* data, size_t len)
    : RcString(len == npos ? std::string_view(data) : std::string_view(data, len)) {}

RcString::RcString(const RcString& other) = default;
RcString::RcString(RcString&& other) noexcept = default;
RcString& RcString::operator=(const RcString& other) = default;
RcString& RcString::operator=(RcString&& other) noexcept = default;

RcString& RcString::operator=(const char* data) {
  initializeStorage(std::string_view(data));
  return *this;
}

RcString& RcString::operator=(std::string_view data) {
  initializeStorage(data);
  return *this;
}

RcString RcString::fromSlice(std::string_view slice) const {
  if (data_.isLong() && slice.size() > kShortStringCapacity) {
    return RcString(data_.long_.storage, slice);
  }
  return RcString(slice);
}

void RcString::dedup() {
  if (data_.isLong()) {
    *this = RcString(std::string_view(*this));
  }
}

RcString::RcString(std::vector<char>&& data) {
  assert(data.size() <= kMaxSize);

  const size_t originalSize = data.size();
  // Null-terminate so data() is safe to use with strlen/string_view(const char*).
  if (data.empty() || data.back() != '\0') {
    data.push_back('\0');
  }
  auto storage = std::make_shared<std::vector<char>>(std::move(data));
  const std::string_view view(storage->data(), originalSize);
  data_.destroyActive();
  std::construct_at(&data_.long_, std::move(storage), view);
}

std::strong_ordering RcString::compareStringViews(std::string_view lhs, std::string_view rhs) {
  const size_t lhsSize = lhs.size();
  const size_t rhsSize = rhs.size();
  const size_t sharedSize = std::min(lhsSize, rhsSize);

  const int retval = std::char_traits<char>::compare(
      lhs.data(), rhs.data(), sharedSize);  // NOLINT(bugprone-suspicious-stringview-data-usage)
  if (retval == 0) {
    return lhsSize <=> rhsSize;
  }
  return retval < 0 ? std::strong_ordering::less : std::strong_ordering::greater;
}

std::string RcString::concatStringViews(std::string_view lhs, std::string_view rhs) {
  std::string result;
  result.reserve(lhs.size() + rhs.size());
  result.append(lhs);
  result.append(rhs);
  return result;
}

void RcString::initializeStorage(std::string_view data) {
  const size_t size = data.size();

  if (size <= kShortStringCapacity) {
    // Copy data before clearing, in case data points into our current storage (self-assignment).
    char buf[kShortStringCapacity];
    std::copy(data.begin(), data.end(), &buf[0]);

    data_.destroyActive();
    std::construct_at(&data_.short_, std::string_view(buf, size));
  } else {
    assert(size < kMaxSize);

    // Null-terminate so data() matches std::string::data() semantics.
    const bool needsNullTerminator = data.back() != '\0';
    auto storage = std::make_shared<std::vector<char>>(size + (needsNullTerminator ? 1 : 0));
    std::copy(data.begin(), data.end(), storage->begin());
    if (needsNullTerminator) {
      (*storage)[size] = '\0';
    }

    const std::string_view view(storage->data(), size);
    data_.destroyActive();
    std::construct_at(&data_.long_, std::move(storage), view);
  }
}

RcString::Storage::~Storage() {
  destroyActive();
}

RcString::Storage::Storage(const Storage& other) {
  if (other.isLong()) {
    std::construct_at(&long_, other.long_);
  } else {
    constructShort(other.short_);
  }
}

RcString::Storage::Storage(Storage&& other) noexcept {
  if (other.isLong()) {
    std::construct_at(&long_, std::move(other.long_));
  } else {
    constructShort(other.short_);
  }
  other.clear();
}

RcString::Storage& RcString::Storage::operator=(const Storage& other) {
  if (this != &other) {
    std::destroy_at(this);
    std::construct_at(this, other);
  }
  return *this;
}

RcString::Storage& RcString::Storage::operator=(Storage&& other) noexcept {
  if (this != &other) {
    std::destroy_at(this);
    std::construct_at(this, std::move(other));
  }
  return *this;
}

void RcString::Storage::destroyActive() {
  if (isLong()) {
    std::destroy_at(&long_);
  } else {
    std::destroy_at(&short_);
  }
}

}  // namespace donner
