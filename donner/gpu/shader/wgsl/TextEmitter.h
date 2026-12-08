#pragma once
/// @file
/// Constexpr-capable text emission for the bounded WGSL module profile.

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "donner/gpu/shader/MslBindingMap.h"
#include "donner/gpu/shader/wgsl/Module.h"

namespace donner::gpu::shader::wgsl {

/// An error produced while projecting a validated module into text.
enum class TextEmitError : uint8_t {
  None,
  InvalidModule,
  SinkTooSmall,
  InvalidArenaReference,
  UnsupportedType,
  UnsupportedBinding,
  UnsupportedEntryPointName,
  UniformLayoutMismatch,
};

/// The result of bounded text emission.
struct TextEmitResult {
  TextEmitError error = TextEmitError::None;

  /// Returns whether the full text was written.
  constexpr bool ok() const { return error == TextEmitError::None; }
};

/// Prefix prepended to MSL entry-point names that collide with MSL keywords, types, or internal
/// emitter identifiers.
inline constexpr std::string_view kMslEntryPointPrefix = "donner_msl_entry_";

/// Returns whether an authored WGSL entry-point name must be prefixed with \ref
/// kMslEntryPointPrefix in the Metal Shading Language projection.
constexpr bool NeedsMslEntryPointMapping(std::string_view name) {
  if (name.starts_with("donner_msl_")) {
    return true;
  }
  constexpr std::string_view kReservedNames[] = {
      // MSL entry/stage, address-space, and Metal standard library names.
      "main", "kernel", "vertex", "fragment", "mesh", "object", "visible", "intersection", "device",
      "constant", "thread", "threadgroup", "threadgroup_imageblock", "ray_data", "object_data",
      "metal", "access", "address", "filter", "mip_filter", "coord", "compare_func", "border_color",
      "sampler", "texture1d", "texture2d", "texture3d", "texturecube", "depth2d",
      // MSL scalar, vector, and matrix built-in types.
      "void", "bool", "bool2", "bool3", "bool4", "char", "char2", "char3", "char4", "uchar",
      "uchar2", "uchar3", "uchar4", "short", "short2", "short3", "short4", "ushort", "ushort2",
      "ushort3", "ushort4", "int", "int2", "int3", "int4", "uint", "uint2", "uint3", "uint4",
      "long", "long2", "long3", "long4", "ulong", "ulong2", "ulong3", "ulong4", "half", "half2",
      "half3", "half4", "half2x2", "half2x3", "half2x4", "half3x2", "half3x3", "half3x4", "half4x2",
      "half4x3", "half4x4", "bfloat", "bfloat2", "bfloat3", "bfloat4", "float", "float2", "float3",
      "float4", "float2x2", "float2x3", "float2x4", "float3x2", "float3x3", "float3x4", "float4x2",
      "float4x3", "float4x4", "double", "size_t", "ptrdiff_t", "intptr_t", "uintptr_t",
      // C++14 keywords.
      "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor", "break", "case",
      "catch", "char16_t", "char32_t", "class", "compl", "const", "constexpr", "const_cast",
      "continue", "decltype", "default", "delete", "do", "dynamic_cast", "else", "enum", "explicit",
      "export", "extern", "false", "for", "friend", "goto", "if", "inline", "mutable", "namespace",
      "new", "noexcept", "not", "not_eq", "nullptr", "operator", "or", "or_eq", "private",
      "protected", "public", "register", "reinterpret_cast", "return", "signed", "sizeof", "static",
      "static_assert", "static_cast", "struct", "switch", "template", "this", "thread_local",
      "throw", "true", "try", "typedef", "typeid", "typename", "union", "unsigned", "using",
      "virtual", "volatile", "wchar_t", "while", "xor", "xor_eq"};
  for (const std::string_view reserved : kReservedNames) {
    if (name == reserved) {
      return true;
    }
  }
  return false;
}

/// Maximum bytes emitted for one text projection, including count-only calls.
inline constexpr uint32_t kMaxTextEmitBytes = 131072;

/// A fixed, caller-owned character sink.
///
/// Emission clears this sink before starting and clears it again on error, so callers never use a
/// prefix of a failed shader.
struct TextSink {
  char* data = nullptr;                            //!< Writable character storage.
  uint32_t capacity = 0;                           //!< Capacity of the data buffer in bytes.
  uint32_t size = 0;                               //!< Number of emitted bytes.
  TextEmitError diagnostic = TextEmitError::None;  //!< First failure reported by emission.

  /// Clears the written range.
  constexpr void clear() {
    size = 0;
    diagnostic = TextEmitError::None;
  }

  /// Appends text or reports that its complete contents do not fit.
  constexpr bool append(std::string_view text) {
    if (text.size() > kMaxTextEmitBytes - size ||
        (data != nullptr && text.size() > capacity - size)) {
      return false;
    }
    for (char character : text) {
      if (data != nullptr) {
        data[size] = character;
      }
      ++size;
    }
    return true;
  }

  /// Appends one character.
  constexpr bool append(char character) {
    if (size == kMaxTextEmitBytes || (data != nullptr && size == capacity)) {
      return false;
    }
    if (data != nullptr) {
      data[size] = character;
    }
    ++size;
    return true;
  }

  /// Returns the complete emitted text.
  constexpr std::string_view view() const {
    return data == nullptr ? std::string_view() : std::string_view(data, size);
  }
};

namespace detail {

/// The exact text of one floating-point value, as an MSL or WGSL literal.
struct FloatText {
  std::array<char, 32> characters = {};  //!< Literal characters.
  uint8_t size = 0;                      //!< Number of characters used.
  bool valid = true;                     //!< False for an infinity or NaN, which has no literal.

  /// Returns the literal. Its storage is this object.
  constexpr std::string_view view() const { return {characters.data(), size}; }

  /// Appends p character.
  constexpr void push(char character) { characters[size++] = character; }

  /// Appends p text.
  constexpr void push(std::string_view text) {
    for (char character : text) {
      push(character);
    }
  }

  /// Appends the decimal digits of p value.
  constexpr void pushDecimal(uint32_t value) {
    if (value >= 10) {
      pushDecimal(value / 10);
    }
    push(static_cast<char>('0' + value % 10));
  }
};

/// An IEEE binary format and the literal spelling of its values.
struct FloatFormat {
  uint32_t exponentBits;    //!< Width of the biased exponent field.
  uint32_t fractionBits;    //!< Width of the stored fraction field.
  uint32_t hexDigits;       //!< Hex digits after the point, covering the whole fraction.
  std::string_view zero;    //!< Spelling of a zero magnitude.
  std::string_view suffix;  //!< Type suffix after the exponent.
};

/// f32 literals: `0x1.555556p-2f`.
inline constexpr FloatFormat kF32Format{8, 23, 6, "0.0f", "f"};

/// WGSL AbstractFloat literals, binary64 without a suffix: `0x1.5555555555555p-2`.
inline constexpr FloatFormat kAbstractFloatFormat{11, 52, 13, "0.0", ""};

/// Formats p bits of p format exactly: the zero spelling for a zero, and otherwise a hex float with
/// a normalized significand, which also spells subnormals exactly. A negative value has a leading
/// minus sign. MSL and WGSL both accept the f32 form, and WGSL the abstract form.
constexpr FloatText FormatFloat(uint64_t bits, const FloatFormat& format) {
  FloatText text;
  const uint32_t signBit = format.exponentBits + format.fractionBits;
  const uint64_t fractionMask = (uint64_t(1) << format.fractionBits) - 1;
  const uint64_t exponentMask = (uint64_t(1) << format.exponentBits) - 1;
  if (((bits >> signBit) & 1) != 0) {
    text.push('-');
  }
  if ((bits & ((uint64_t(1) << signBit) - 1)) == 0) {
    text.push(format.zero);
    return text;
  }
  const uint64_t exponent = (bits >> format.fractionBits) & exponentMask;
  const int32_t bias = static_cast<int32_t>(exponentMask >> 1);
  if (exponent == exponentMask) {
    text.valid = false;
    return text;
  }
  uint64_t fraction = bits & fractionMask;
  int32_t power = static_cast<int32_t>(exponent) - bias;
  if (exponent == 0) {
    int32_t shift = 0;
    for (uint64_t leading = uint64_t(1) << (format.fractionBits - 1); (fraction & leading) == 0;
         leading >>= 1) {
      ++shift;
    }
    fraction = (fraction << (shift + 1)) & fractionMask;
    power = -bias - shift;
  }
  fraction <<= format.hexDigits * 4 - format.fractionBits;
  text.push("0x1.");
  constexpr char kHex[] = "0123456789abcdef";
  for (int32_t digit = static_cast<int32_t>(format.hexDigits) - 1; digit >= 0; --digit) {
    text.push(kHex[(fraction >> (digit * 4)) & 0xfu]);
  }
  text.push('p');
  if (power < 0) {
    text.push('-');
  }
  text.pushDecimal(static_cast<uint32_t>(power < 0 ? -power : power));
  text.push(format.suffix);
  return text;
}

class MslTextEmitter {
public:
  constexpr MslTextEmitter(const Module& module, TextSink& sink) : module_(module), sink_(sink) {}

  constexpr TextEmitResult emit() {
    sink_.clear();
    if (!module_.isValid() || module_.sourceByteCount > ModuleLimits::kMaxSourceBytes) {
      return fail(TextEmitError::InvalidModule);
    }
    if (!everyBindingFitsArgumentTables()) {
      return fail(TextEmitError::UnsupportedBinding);
    }
    text("#include <metal_stdlib>\nusing namespace metal;\n\n");
    for (uint16_t index = 0; index < module_.structCount; ++index) {
      if (error_ != TextEmitError::None) {
        return finish();
      }
      emitStruct(index);
      newline();
    }
    emitArrayHelpers();
    emitTextureHelpers();
    for (uint16_t index = 0; index < module_.functionCount; ++index) {
      if (error_ != TextEmitError::None) {
        return finish();
      }
      emitFunction(index);
      newline();
    }
    for (uint16_t index = 0; index < module_.functionCount; ++index) {
      const Stage stage = module_.functions[index].stage;
      if (stage == Stage::Vertex || stage == Stage::Fragment) {
        emitGraphicsWrapper(index);
      }
    }
    return finish();
  }

private:
  const Module& module_;
  TextSink& sink_;
  TextEmitError error_ = TextEmitError::None;
  uint8_t indent_ = 0;

  /// Returns whether every declared binding has an argument-table slot. Checked over the whole
  /// arena rather than per emitted parameter, because reflection turns a declared binding into a
  /// bind group layout entry whether or not an entry point references it, and Metal's argument
  /// tables are narrower than the binding index range this frontend accepts.
  constexpr bool everyBindingFitsArgumentTables() const {
    for (uint16_t index = 0; index < module_.bindingCount; ++index) {
      if (!bindingFitsArgumentTables(module_.bindings[index])) {
        return false;
      }
    }
    return true;
  }

  /// Returns whether `binding` has a Metal argument-table slot of its kind.
  /// @param binding Binding to place.
  static constexpr bool bindingFitsArgumentTables(const Binding& binding) {
    const uint32_t tableSize =
        binding.kind == BindingKind::Uniform || binding.kind == BindingKind::ReadOnlyStorage
            ? kMslBufferBindingCount
        : binding.kind == BindingKind::Sampler ? kMslSamplerBindingCount
                                               : kMslTextureBindingCount;
    return binding.group == 0 && binding.binding < tableSize;
  }

  constexpr TextEmitResult fail(TextEmitError error) {
    if (error_ == TextEmitError::None) {
      error_ = error;
    }
    sink_.size = 0;
    sink_.diagnostic = error_;
    return TextEmitResult{error_};
  }

  constexpr TextEmitResult finish() {
    if (error_ != TextEmitError::None) {
      sink_.size = 0;
      sink_.diagnostic = error_;
    }
    return TextEmitResult{error_};
  }

  constexpr void text(std::string_view value) {
    if (error_ == TextEmitError::None && !sink_.append(value)) {
      error_ = TextEmitError::SinkTooSmall;
    }
  }

  constexpr void character(char value) {
    if (error_ == TextEmitError::None && !sink_.append(value)) {
      error_ = TextEmitError::SinkTooSmall;
    }
  }

  constexpr void uintText(uint32_t value) {
    char digits[10] = {};
    uint8_t count = 0;
    do {
      digits[count++] = static_cast<char>('0' + value % 10);
      value /= 10;
    } while (value != 0);
    while (count != 0) {
      character(digits[--count]);
    }
  }

  constexpr void intText(int32_t value) {
    if (value < 0) {
      character('-');
      uintText(static_cast<uint32_t>(-(static_cast<int64_t>(value))));
    } else {
      uintText(static_cast<uint32_t>(value));
    }
  }

  constexpr void indentation() {
    for (uint8_t index = 0; index < indent_; ++index) {
      text("  ");
    }
  }

  constexpr void newline() { character('\n'); }

  constexpr bool validId(ArenaId id, uint16_t count) const {
    return id != kInvalidArenaId && id < count;
  }

  constexpr bool validName(std::string_view name) const {
    if (name.empty()) {
      return false;
    }
    const auto start = [](char ch) constexpr {
      return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
    };
    if (!start(name.front())) {
      return false;
    }
    for (char ch : name) {
      if (!start(ch) && (ch < '0' || ch > '9')) {
        return false;
      }
    }
    return true;
  }

  constexpr void emitEntryPointName(std::string_view name) {
    if (NeedsMslEntryPointMapping(name)) {
      text(kMslEntryPointPrefix);
    }
    text(name);
  }

  constexpr void prefixed(std::string_view prefix, NameRef name) {
    const std::string_view sourceName = module_.name(name);
    if (!validName(sourceName)) {
      error_ = TextEmitError::InvalidModule;
      return;
    }
    text(prefix);
    text(sourceName);
  }

  constexpr void type(const Type& value) {
    if (value.lanes < 1 || value.lanes > 4) {
      error_ = TextEmitError::UnsupportedType;
      return;
    }
    emitTypeKind(value);
  }

  constexpr void emitTypeKind(const Type& value) {
    switch (value.kind) {
      case TypeKind::AbstractInt:
      case TypeKind::AbstractFloat: error_ = TextEmitError::UnsupportedType; return;
      case TypeKind::Void: text("void"); return;
      case TypeKind::Struct: emitStructType(value); return;
      case TypeKind::Matrix: emitMatrixType(value); return;
      case TypeKind::Array: emitArrayType(value); return;
      case TypeKind::Pointer: emitPointerType(value); return;
      case TypeKind::Sampler: text("sampler"); return;
      case TypeKind::SampledTexture2d: text("texture2d<float, access::read>"); return;
      case TypeKind::StorageTexture2d:
        if (!value.hasSupportedStorageFormat()) {
          error_ = TextEmitError::UnsupportedType;
        }
        text("texture2d<float, access::write>");
        return;
      default: emitScalarType(value); return;
    }
  }

  constexpr void emitPointerType(const Type& value) {
    text("thread ");
    type(value.elementType());
    character('&');
  }

  constexpr void emitArrayType(const Type& value) {
    if (value.arrayCount == 0 || !value.elementType().isNumeric()) {
      error_ = TextEmitError::UnsupportedType;
      return;
    }
    text("array<");
    type(value.elementType());
    text(", ");
    uintText(value.arrayCount);
    character('>');
    return;
  }

  constexpr void emitScalarType(const Type& value) {
    constexpr std::string_view kNames[] = {"bool", "int", "uint", "float"};
    const uint8_t index = static_cast<uint8_t>(value.kind) - static_cast<uint8_t>(TypeKind::Bool);
    if (index >= sizeof(kNames) / sizeof(kNames[0])) {
      error_ = TextEmitError::UnsupportedType;
      return;
    }
    text(kNames[index]);
    if (value.lanes != 1) {
      uintText(value.lanes);
    }
  }

  constexpr void emitStructType(const Type& value) {
    if (!validId(value.structId, module_.structCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    prefixed("donner_msl_struct_", module_.structs[value.structId].name);
  }

  constexpr void emitMatrixType(const Type& value) {
    text("float");
    uintText(value.columns);
    character('x');
    uintText(value.rows);
  }

  constexpr uint32_t typeAlignment(const Type& value) const {
    if (value.kind == TypeKind::Struct) {
      return module_.typeAlignment(value);
    }
    if (value.kind == TypeKind::Matrix) {
      return value.rows == 2 ? 8 : 16;
    }
    if (value.kind == TypeKind::Array) {
      return typeAlignment(value.elementType());
    }
    if (!value.isNumeric() && value.kind != TypeKind::Bool) {
      return 0;
    }
    return value.lanes == 1 ? 4 : value.lanes == 2 ? 8 : 16;
  }

  constexpr uint32_t typeSize(const Type& value) const {
    if (value.kind == TypeKind::Struct) {
      return module_.typeSize(value);
    }
    if (value.kind == TypeKind::Matrix) {
      return typeAlignment(value) * value.columns;
    }
    if (value.kind == TypeKind::Array) {
      return module_.arrayStride(value) * value.arrayCount;
    }
    if (!value.isNumeric() && value.kind != TypeKind::Bool) {
      return 0;
    }
    return value.lanes == 1 ? 4 : value.lanes == 2 ? 8 : 16;
  }

  constexpr void emitStruct(uint16_t structId) {
    if (structId >= module_.structCount) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const Struct& structure = module_.structs[structId];
    const bool buffer = structIsBuffer(structId);
    if (!validId(structure.firstMember, module_.structMemberCount) ||
        structure.memberCount > module_.structMemberCount - structure.firstMember) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    text("struct ");
    prefixed("donner_msl_struct_", structure.name);
    text(" {\n");
    ++indent_;
    StructLayoutState layout;
    emitStructMembers(structure, buffer, &layout);
    if (error_ != TextEmitError::None) {
      return;
    }
    validateStructLayout(structure, buffer, layout);
    if (error_ != TextEmitError::None) {
      return;
    }
    --indent_;
    text("};\n");
  }

  struct StructLayoutState {
    uint32_t offset = 0;
    uint32_t maximumAlignment = 1;
  };

  constexpr void emitStructMembers(const Struct& structure, bool buffer,
                                   StructLayoutState* layout) {
    for (uint16_t index = 0; index < structure.memberCount; ++index) {
      emitStructMemberWithLayout(module_.structMembers[structure.firstMember + index], buffer,
                                 layout);
      if (error_ != TextEmitError::None) {
        return;
      }
    }
  }

  constexpr void emitStructMemberWithLayout(const StructMember& member, bool buffer,
                                            StructLayoutState* layout) {
    const uint32_t alignment = typeAlignment(member.type);
    const uint32_t size = typeSize(member.type);
    if (!validMemberLayout(member, buffer, alignment, size)) {
      return;
    }
    layout->offset = ((layout->offset + alignment - 1) / alignment) * alignment;
    if (buffer && member.offset != layout->offset) {
      error_ = TextEmitError::UniformLayoutMismatch;
      return;
    }
    layout->offset += size;
    if (alignment > layout->maximumAlignment) {
      layout->maximumAlignment = alignment;
    }
    emitStructMember(member);
  }

  constexpr bool validMemberLayout(const StructMember& member, bool buffer, uint32_t alignment,
                                   uint32_t size) {
    if (alignment == 0 || size == 0 ||
        (buffer && (member.alignment != alignment || member.size != size))) {
      error_ = TextEmitError::UniformLayoutMismatch;
      return false;
    }
    return true;
  }

  constexpr void validateStructLayout(const Struct& structure, bool buffer,
                                      const StructLayoutState& layout) {
    const uint32_t naturalSize =
        ((layout.offset + layout.maximumAlignment - 1) / layout.maximumAlignment) *
        layout.maximumAlignment;
    if (buffer &&
        (structure.alignment != layout.maximumAlignment || structure.size != naturalSize)) {
      error_ = TextEmitError::UniformLayoutMismatch;
    }
  }

  constexpr bool containsStruct(Type type, uint16_t wanted, uint16_t depth = 0) {
    if (type.kind != TypeKind::Array && type.kind != TypeKind::Struct) {
      return false;
    }
    if (depth > ModuleLimits::kMaxStructs) {
      error_ = TextEmitError::InvalidModule;
      return false;
    }
    if (type.kind == TypeKind::Array) {
      return containsStruct(type.elementType(), wanted, depth + 1);
    }
    if (type.kind != TypeKind::Struct || type.structId >= module_.structCount) {
      return false;
    }
    if (type.structId == wanted) {
      return true;
    }
    const Struct& structure = module_.structs[type.structId];
    for (uint16_t i = 0; i < structure.memberCount; ++i) {
      if (containsStruct(module_.structMembers[structure.firstMember + i].type, wanted,
                         depth + 1)) {
        return true;
      }
    }
    return false;
  }

  constexpr bool structIsBuffer(uint16_t structId) {
    for (uint16_t i = 0; i < module_.bindingCount; ++i) {
      if (containsStruct(module_.bindings[i].type, structId)) {
        return true;
      }
    }
    return false;
  }

  constexpr void emitStructMember(const StructMember& member) {
    indentation();
    type(member.type);
    character(' ');
    prefixed("donner_msl_member_", member.name);
    text(";\n");
  }

  constexpr bool usesRuntimeArrays(uint32_t mask = ~uint32_t(0)) const {
    for (uint16_t i = 0; i < module_.bindingCount; ++i) {
      if ((mask & (uint32_t(1) << i)) && module_.bindings[i].type.kind == TypeKind::Array &&
          module_.bindings[i].type.arrayCount == 0) {
        return true;
      }
    }
    return false;
  }

  constexpr void emitArrayHelpers() {
    if (!usesRuntimeArrays()) {
      return;
    }
    text(
        "template<typename T> T donner_msl_array_load(const device T* data, uint count, uint "
        "index) {\n");
    text("  if (count == 0u) return T{};\n  return data[min(index, count - 1u)];\n}\n");
    text(
        "template<typename T> T donner_msl_array_load(const device T* data, uint count, int index) "
        "{\n");
    text("  return donner_msl_array_load(data, count, uint(max(index, 0)));\n}\n\n");
  }

  constexpr void bindingName(uint16_t id) {
    if (id >= module_.bindingCount) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    prefixed("donner_msl_binding_", module_.bindings[id].name);
  }

  constexpr void resourceParameters(bool attributes, uint32_t mask) {
    bool comma = false;
    for (uint16_t index = 0; index < module_.bindingCount; ++index) {
      if (!(mask & (uint32_t(1) << index))) {
        continue;
      }
      if (comma) {
        text(", ");
      }
      comma = true;
      if (!bindingFitsArgumentTables(module_.bindings[index])) {
        error_ = TextEmitError::UnsupportedBinding;
        return;
      }
      emitResourceParameter(index, attributes);
    }
    if (usesRuntimeArrays(mask)) {
      if (comma) {
        text(", ");
      }
      text("constant uint* donner_msl_lengths");
      if (attributes) {
        text(" [[buffer(");
        uintText(kMslBufferLengthsIndex);
        text(")]]");
      }
    }
  }

  constexpr void emitResourceParameter(uint16_t index, bool attributes) {
    const Binding& binding = module_.bindings[index];
    switch (binding.kind) {
      case BindingKind::Uniform:
        text("constant ");
        type(binding.type);
        text("& ");
        bindingName(index);
        if (attributes) {
          text(" [[buffer(");
          uintText(MslBufferIndex(binding.binding));
          text(")]]");
        }
        break;
      case BindingKind::ReadOnlyStorage:
        text("const device ");
        type(binding.type.kind == TypeKind::Array ? binding.type.elementType() : binding.type);
        text(binding.type.kind == TypeKind::Array ? "* " : "& ");
        bindingName(index);
        if (attributes) {
          text(" [[buffer(");
          uintText(MslBufferIndex(binding.binding));
          text(")]]");
        }
        break;
      case BindingKind::Sampler:
        type(binding.type);
        character(' ');
        bindingName(index);
        if (attributes) {
          text(" [[sampler(");
          uintText(MslSamplerIndex(binding.binding));
          text(")]]");
        }
        break;
      case BindingKind::SampledTexture:
      case BindingKind::StorageTexture: emitTextureParameter(index, attributes); break;
    }
  }

  constexpr void emitTextureParameter(uint16_t index, bool attributes) {
    const Binding& binding = module_.bindings[index];
    if (binding.kind == BindingKind::SampledTexture && binding.sampled) {
      text("texture2d<float, access::sample>");
    } else {
      type(binding.type);
    }
    character(' ');
    bindingName(index);
    if (attributes) {
      text(" [[texture(");
      uintText(MslTextureIndex(binding.binding));
      text(")]]");
    }
  }

  constexpr void forwardingParameters(uint32_t mask) {
    bool comma = false;
    for (uint16_t index = 0; index < module_.bindingCount; ++index) {
      if (!(mask & (uint32_t(1) << index))) {
        continue;
      }
      if (comma) {
        text(", ");
      }
      bindingName(index);
      comma = true;
    }
    if (usesRuntimeArrays(mask)) {
      if (comma) {
        text(", ");
      }
      text("donner_msl_lengths");
    }
  }

  constexpr void emitTextureHelpers() {
    bool sampled = false;
    for (uint16_t i = 0; i < module_.bindingCount; ++i) {
      sampled |= module_.bindings[i].sampled;
    }
    if (sampled) {
      text(
          "template<access A>\nfloat4 donner_msl_texture_load(texture2d<float, A> texture, int2 "
          "coord, int level) {\n");
    } else {
      text(
          "float4 donner_msl_texture_load(texture2d<float, access::read> texture, int2 coord, int "
          "level) {\n");
    }
    text("  if (level < 0 || uint(level) >= texture.get_num_mip_levels()) return float4(0.0f);\n");
    text("  uint mip = uint(level);\n");
    text("  uint2 size(texture.get_width(mip), texture.get_height(mip));\n");
    text("  if (any(coord < int2(0)) || any(uint2(coord) >= size)) return float4(0.0f);\n");
    text("  return texture.read(uint2(coord), mip);\n}\n\n");
    text(
        "void donner_msl_texture_store(texture2d<float, access::write> texture, int2 coord, float4 "
        "value) {\n");
    text("  uint2 size(texture.get_width(), texture.get_height());\n");
    text("  if (any(coord < int2(0)) || any(uint2(coord) >= size)) return;\n");
    text("  texture.write(value, uint2(coord));\n}\n\n");
  }

  constexpr void symbolName(ArenaId id) {
    if (!validId(id, module_.symbolCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const Symbol& symbol = module_.symbols[id];
    if (symbol.kind == SymbolKind::Binding) {
      if (!validId(symbol.bindingId, module_.bindingCount)) {
        error_ = TextEmitError::InvalidArenaReference;
        return;
      }
      bindingName(symbol.bindingId);
      return;
    }
    prefixed("donner_msl_symbol_", symbol.name);
    character('_');
    uintText(id);
  }

  constexpr void floatText(uint32_t bits) {
    const FloatText literal = FormatFloat(bits, kF32Format);
    if (!literal.valid) {
      error_ = TextEmitError::InvalidModule;
      return;
    }
    text(literal.view());
  }

  constexpr void expression(ArenaId id) {
    if (error_ != TextEmitError::None) {
      return;
    }
    if (!validId(id, module_.expressionCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    emitExpressionNode(module_.expressions[id]);
  }

  constexpr void emitExpressionNode(const Expression& node) {
    if (node.kind <= ExpressionKind::Construct) {
      emitValueExpression(node);
      return;
    }
    emitCallExpression(node);
  }

  constexpr void emitValueExpression(const Expression& node) {
    switch (node.kind) {
      case ExpressionKind::Zero:
        type(node.type);
        text("{}");
        return;
      case ExpressionKind::Literal: emitLiteral(node); return;
      case ExpressionKind::Symbol: symbolName(static_cast<ArenaId>(node.payload)); return;
      case ExpressionKind::Unary: emitUnary(node); return;
      case ExpressionKind::Binary: emitBinary(node); return;
      case ExpressionKind::Member: emitMember(node); return;
      case ExpressionKind::Swizzle: emitSwizzle(node); return;
      case ExpressionKind::Construct: emitConstruct(node); return;
      default: error_ = TextEmitError::InvalidModule; return;
    }
  }

  constexpr void emitCallExpression(const Expression& node) {
    switch (node.kind) {
      // Pointer parameters lower to `thread T&`, so both operators emit the referenced value.
      case ExpressionKind::AddressOf:
      case ExpressionKind::Deref: emitChild(node, 0); return;
      case ExpressionKind::Convert: emitConversion(node); return;
      case ExpressionKind::BuiltinCall: emitBuiltin(node); return;
      case ExpressionKind::FunctionCall: emitFunctionCall(node); return;
      case ExpressionKind::Index: emitIndex(node); return;
      default: error_ = TextEmitError::InvalidModule; return;
    }
  }

  constexpr void emitChild(const Expression& node, uint8_t index) {
    if (index >= node.operandCount) {
      error_ = TextEmitError::InvalidArenaReference;
    } else {
      expression(node.operands[index]);
    }
  }

  constexpr void emitUnary(const Expression& node) {
    if (static_cast<UnaryOp>(node.payload) == UnaryOp::Negate && node.type.kind == TypeKind::I32) {
      text("as_type<");
      type(node.type);
      text(">(");
      Type unsignedType = node.type;
      unsignedType.kind = TypeKind::U32;
      vectorConstant(unsignedType, "0u");
      text(" - as_type<");
      type(unsignedType);
      text(">(");
      emitChild(node, 0);
      text("))");
      return;
    }
    character('(');
    text(static_cast<UnaryOp>(node.payload) == UnaryOp::Negate ? "-" : "!");
    emitChild(node, 0);
    character(')');
    return;
  }

  constexpr void emitMember(const Expression& node) {
    emitChild(node, 0);
    character('.');
    if (!validId(static_cast<ArenaId>(node.payload), module_.structMemberCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    prefixed("donner_msl_member_", module_.structMembers[node.payload].name);
    return;
  }

  constexpr void emitSwizzle(const Expression& node) {
    emitChild(node, 0);
    character('.');
    const uint32_t packed = node.payload;
    const uint8_t count = static_cast<uint8_t>(packed >> 8);
    if (count == 0 || count > 4) {
      error_ = TextEmitError::InvalidModule;
      return;
    }
    constexpr char kComponents[] = {'x', 'y', 'z', 'w'};
    for (uint8_t index = 0; index < count; ++index) {
      const uint8_t component = static_cast<uint8_t>((packed >> (index * 2)) & 3u);
      character(kComponents[component]);
    }
    return;
  }

  constexpr void emitConstruct(const Expression& node) {
    const bool aggregate = node.type.kind == TypeKind::Array || node.type.kind == TypeKind::Struct;
    if (!aggregate && node.operandCount == 1 &&
        module_.expressions[node.operands[0]].type.lanes == node.type.lanes &&
        module_.expressions[node.operands[0]].type.kind != node.type.kind) {
      emitConversion(node);
      return;
    }
    type(node.type);
    character(aggregate ? '{' : '(');
    for (uint8_t index = 0; index < node.operandCount; ++index) {
      if (index != 0) {
        text(", ");
      }
      emitChild(node, index);
    }
    character(aggregate ? '}' : ')');
    return;
  }

  constexpr void emitLiteral(const Expression& node) {
    switch (node.type.kind) {
      case TypeKind::Bool: text(node.payload == 0 ? "false" : "true"); return;
      case TypeKind::I32:
        text("int(");
        intText(std::bit_cast<int32_t>(node.payload));
        character(')');
        return;
      case TypeKind::U32:
        uintText(node.payload);
        text("u");
        return;
      case TypeKind::F32: floatText(node.payload); return;
      default: error_ = TextEmitError::UnsupportedType; return;
    }
  }

  constexpr void emitBinary(const Expression& node) {
    constexpr std::string_view kOperators[] = {
        "+", "-", "*", "/", "%", "<", "<=", ">", ">=", "==", "!=", "&&", "||", "&"};
    const uint32_t op = node.payload;
    if (op == static_cast<uint32_t>(BinaryOp::ShiftLeft) ||
        op == static_cast<uint32_t>(BinaryOp::ShiftRight)) {
      emitShift(node, static_cast<BinaryOp>(op));
      return;
    }
    if (op >= sizeof(kOperators) / sizeof(kOperators[0])) {
      error_ = TextEmitError::InvalidModule;
      return;
    }
    if ((node.type.kind == TypeKind::I32 || node.type.kind == TypeKind::U32) &&
        (op == static_cast<uint32_t>(BinaryOp::Add) || op == static_cast<uint32_t>(BinaryOp::Sub) ||
         op == static_cast<uint32_t>(BinaryOp::Mul) || op == static_cast<uint32_t>(BinaryOp::Div) ||
         op == static_cast<uint32_t>(BinaryOp::Mod))) {
      emitIntegerBinary(node, static_cast<BinaryOp>(op));
      return;
    }
    character('(');
    expression(node.operands[0]);
    character(' ');
    text(kOperators[op]);
    character(' ');
    expression(node.operands[1]);
    character(')');
  }

  /// Emits a shift with WGSL's semantics. WGSL takes a runtime amount modulo the 32-bit width
  /// while MSL leaves an amount at or above it undefined, so a computed amount is masked; a
  /// literal amount is validated below 32. MSL also leaves a negative or overflowing signed left
  /// shift undefined, so an i32 shifts left as uint bits. An i32 shifts right arithmetically.
  /// @param node Shift node. @param op ShiftLeft or ShiftRight.
  constexpr void emitShift(const Expression& node, BinaryOp op) {
    if (node.operandCount != 2 || !validId(node.operands[0], module_.expressionCount) ||
        !validId(node.operands[1], module_.expressionCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const bool asUnsigned = op == BinaryOp::ShiftLeft && node.type.kind == TypeKind::I32;
    Type unsignedType = node.type;
    unsignedType.kind = TypeKind::U32;
    if (asUnsigned) {
      text("as_type<");
      type(node.type);
      text(">(");
    }
    character('(');
    if (asUnsigned) {
      emitUnsignedOperand(node, 0, unsignedType);
    } else {
      expression(node.operands[0]);
    }
    text(op == BinaryOp::ShiftLeft ? " << " : " >> ");
    if (module_.expressions[node.operands[1]].kind == ExpressionKind::Literal) {
      expression(node.operands[1]);
    } else {
      character('(');
      expression(node.operands[1]);
      text(" & ");
      if (unsignedType.lanes == 1) {
        text("31u");
      } else {
        vectorConstant(unsignedType, "31u");
      }
      character(')');
    }
    character(')');
    if (asUnsigned) {
      character(')');
    }
  }

  constexpr void emitRuntimeArrayIndex(const Expression& node, const Type& array) {
    const Expression& base = module_.expressions[node.operands[0]];
    if (base.kind != ExpressionKind::Symbol || base.payload >= module_.symbolCount) {
      error_ = TextEmitError::InvalidModule;
      return;
    }
    const Symbol& symbol = module_.symbols[base.payload];
    if (symbol.kind != SymbolKind::Binding || symbol.bindingId >= module_.bindingCount ||
        module_.arrayStride(array) == 0) {
      error_ = TextEmitError::InvalidModule;
      return;
    }
    text("donner_msl_array_load(");
    bindingName(symbol.bindingId);
    text(", donner_msl_lengths[");
    uintText(module_.bindings[symbol.bindingId].binding);
    text("] / ");
    uintText(module_.arrayStride(array));
    text("u, ");
    expression(node.operands[1]);
    character(')');
  }

  constexpr void emitIndex(const Expression& node) {
    if (!validIndexOperands(node)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const Type& array = module_.expressions[node.operands[0]].type;
    const Type& index = module_.expressions[node.operands[1]].type;
    if (array.kind == TypeKind::Matrix) {
      emitMatrixIndex(node, array);
      return;
    }
    if (array.kind == TypeKind::Array && array.arrayCount == 0) {
      emitRuntimeArrayIndex(node, array);
      return;
    }
    if (!validFixedArrayIndex(array, index)) {
      error_ = TextEmitError::UnsupportedType;
      return;
    }
    emitFixedArrayIndex(node, array, index);
  }

  constexpr bool validIndexOperands(const Expression& node) const {
    return node.operandCount == 2 && validId(node.operands[0], module_.expressionCount) &&
           validId(node.operands[1], module_.expressionCount);
  }

  constexpr void emitMatrixIndex(const Expression& node, const Type& matrix) {
    if (node.payload >= matrix.columns) {
      error_ = TextEmitError::InvalidModule;
      return;
    }
    expression(node.operands[0]);
    character('[');
    uintText(node.payload);
    character(']');
  }

  constexpr bool validFixedArrayIndex(const Type& array, const Type& index) const {
    return array.kind == TypeKind::Array && array.elementType().isNumeric() &&
           array.arrayCount != 0 && (index.kind == TypeKind::I32 || index.kind == TypeKind::U32) &&
           index.lanes == 1;
  }

  constexpr void emitFixedArrayIndex(const Expression& node, const Type& array, const Type& index) {
    expression(node.operands[0]);
    text("[");
    if (index.kind == TypeKind::I32) {
      emitSignedArrayIndex(node, array.arrayCount);
    } else {
      emitUnsignedArrayIndex(node, array.arrayCount);
    }
    text("]");
  }

  constexpr void emitSignedArrayIndex(const Expression& node, uint16_t count) {
    text("uint(clamp(");
    expression(node.operands[1]);
    text(", int(0), int(");
    uintText(count - 1);
    text(")))");
  }

  constexpr void emitUnsignedArrayIndex(const Expression& node, uint16_t count) {
    text("min(");
    expression(node.operands[1]);
    text(", ");
    uintText(count - 1);
    text("u)");
  }

  constexpr void vectorConstant(const Type& valueType, std::string_view scalar) {
    type(valueType);
    character('(');
    text(scalar);
    character(')');
  }

  constexpr void emitIntegerBinary(const Expression& node, BinaryOp op) {
    const bool signedValue = node.type.kind == TypeKind::I32;
    if (op == BinaryOp::Add || op == BinaryOp::Sub || op == BinaryOp::Mul) {
      text("as_type<");
      type(node.type);
      text(">(");
      Type unsignedType = node.type;
      unsignedType.kind = TypeKind::U32;
      emitUnsignedOperand(node, 0, unsignedType);
      text(" ");
      text(op == BinaryOp::Add ? "+" : op == BinaryOp::Sub ? "-" : "*");
      text(" ");
      emitUnsignedOperand(node, 1, unsignedType);
      text(")");
      return;
    }
    character('(');
    expression(node.operands[0]);
    text(op == BinaryOp::Div ? " / " : " % ");
    text("select(");
    emitResultOperand(node, 1);
    text(", ");
    vectorConstant(node.type, signedValue ? "1" : "1u");
    text(", ((");
    emitResultOperand(node, 1);
    text(" == ");
    vectorConstant(node.type, signedValue ? "0" : "0u");
    text(")");
    if (signedValue) {
      text(node.type.lanes == 1 ? " || ((" : " | ((");
      expression(node.operands[0]);
      text(" == ");
      vectorConstant(node.type, "int(-2147483647 - 1)");
      text(") & (");
      emitResultOperand(node, 1);
      text(" == ");
      vectorConstant(node.type, "-1");
      text("))");
    }
    text("))");
    character(')');
  }

  constexpr void emitResultOperand(const Expression& node, uint8_t operandIndex) {
    if (operandIndex >= node.operandCount ||
        !validId(node.operands[operandIndex], module_.expressionCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const Type operandType = module_.expressions[node.operands[operandIndex]].type;
    if (operandType.lanes == 1 && node.type.lanes > 1) {
      type(node.type);
      character('(');
      expression(node.operands[operandIndex]);
      character(')');
    } else {
      expression(node.operands[operandIndex]);
    }
  }

  constexpr void emitUnsignedOperand(const Expression& node, uint8_t operandIndex,
                                     const Type& unsignedType) {
    if (operandIndex >= node.operandCount ||
        !validId(node.operands[operandIndex], module_.expressionCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const Type operandType = module_.expressions[node.operands[operandIndex]].type;
    text("as_type<");
    type(unsignedType);
    text(">(");
    if (operandType.lanes == 1 && unsignedType.lanes > 1) {
      Type splatType = operandType;
      splatType.lanes = unsignedType.lanes;
      type(splatType);
      character('(');
      expression(node.operands[operandIndex]);
      character(')');
    } else {
      expression(node.operands[operandIndex]);
    }
    character(')');
  }

  constexpr void emitConversion(const Expression& node) {
    if (node.operandCount != 1 || !validId(node.operands[0], module_.expressionCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const Type& source = module_.expressions[node.operands[0]].type;
    if ((node.type.kind == TypeKind::I32 || node.type.kind == TypeKind::U32) &&
        source.kind == TypeKind::F32) {
      Type floatingTarget = node.type;
      floatingTarget.kind = TypeKind::F32;
      type(node.type);
      text("(select(clamp(");
      expression(node.operands[0]);
      text(", ");
      if (node.type.kind == TypeKind::I32) {
        vectorConstant(floatingTarget, "-0x1.000000p31f");
        text(", ");
        vectorConstant(floatingTarget, "0x1.fffffep30f");
      } else {
        vectorConstant(floatingTarget, "0.0f");
        text(", ");
        vectorConstant(floatingTarget, "0x1.fffffep31f");
      }
      text("), ");
      vectorConstant(floatingTarget, "0.0f");
      text(", isnan(");
      expression(node.operands[0]);
      text(")))");
      return;
    }
    if ((node.type.kind == TypeKind::I32 || node.type.kind == TypeKind::U32) &&
        (source.kind == TypeKind::I32 || source.kind == TypeKind::U32) &&
        source.kind != node.type.kind) {
      text("as_type<");
      type(node.type);
      text(">(");
      expression(node.operands[0]);
      text(")");
      return;
    }
    type(node.type);
    character('(');
    expression(node.operands[0]);
    character(')');
  }

  constexpr void expressionList(const Expression& node, uint8_t start = 0) {
    for (uint8_t index = start; index < node.operandCount; ++index) {
      if (error_ != TextEmitError::None) {
        return;
      }
      if (index != start) {
        text(", ");
      }
      expression(node.operands[index]);
    }
  }

  /// Returns a Metal function name backed by static string literals.
  static constexpr std::string_view BuiltinName(Builtin builtin) {
    struct NamedBuiltin {
      Builtin builtin;
      std::string_view name;
    };
    constexpr NamedBuiltin kNames[] = {
        {Builtin::Sin, "sin"},
        {Builtin::Cos, "cos"},
        {Builtin::Pow, "pow"},
        {Builtin::Mix, "mix"},
        {Builtin::Floor, "floor"},
        {Builtin::Sign, "sign"},
        {Builtin::All, "all"},
        {Builtin::Abs, "abs"},
        {Builtin::Max, "max"},
        {Builtin::Round, "rint"},
        {Builtin::Sqrt, "sqrt"},
        {Builtin::Dot, "dot"},
        {Builtin::Length, "length"},
        {Builtin::Normalize, "normalize"},
        {Builtin::Saturate, "saturate"},
        {Builtin::Fract, "fract"},
        {Builtin::Fwidth, "fwidth"},
        {Builtin::Any, "any"},
        {Builtin::Clamp, "clamp"},
        {Builtin::Min, "min"},
        {Builtin::Ceil, "ceil"},
        {Builtin::Exp, "exp"},
        {Builtin::TextureLoad, "donner_msl_texture_load"},
    };
    for (const NamedBuiltin& entry : kNames) {
      if (entry.builtin == builtin) {
        return entry.name;
      }
    }
    return {};
  }

  constexpr void emitBuiltin(const Expression& node) {
    if (node.payload == uint32_t(Builtin::TextureSample) ||
        node.payload == uint32_t(Builtin::TextureSampleLevel)) {
      emitChild(node, 0);
      text(".sample(");
      emitChild(node, 1);
      text(", ");
      emitChild(node, 2);
      if (node.payload == uint32_t(Builtin::TextureSampleLevel)) {
        text(", level(");
        emitChild(node, 3);
        character(')');
      }
      character(')');
      return;
    }
    const Builtin builtin = static_cast<Builtin>(node.payload);
    switch (builtin) {
      case Builtin::Select:
        text("select(");
        expression(node.operands[0]);
        text(", ");
        expression(node.operands[1]);
        text(", ");
        expression(node.operands[2]);
        character(')');
        return;
      case Builtin::TextureDimensions:
        text("uint2(");
        expression(node.operands[0]);
        text(".get_width(), ");
        expression(node.operands[0]);
        text(".get_height())");
        return;
      case Builtin::TextureStore: error_ = TextEmitError::InvalidModule; return;
      default:
        const std::string_view name = BuiltinName(builtin);
        if (!name.empty()) {
          emitNamedBuiltin(name, node);
        }
        return;
    }
  }

  constexpr void emitNamedBuiltin(std::string_view name, const Expression& node) {
    text(name);
    character('(');
    expressionList(node);
    character(')');
  }

  constexpr void emitFunctionCall(const Expression& node) {
    if (!validId(static_cast<ArenaId>(node.payload), module_.functionCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const Function& function = module_.functions[node.payload];
    if (function.stage != Stage::None) {
      error_ = TextEmitError::InvalidModule;
      return;
    }
    prefixed("donner_msl_function_", function.name);
    character('(');
    forwardingParameters(function.resourceMask);
    for (uint8_t index = 0; index < node.operandCount; ++index) {
      if (function.resourceMask != 0 || index != 0) {
        text(", ");
      }
      expression(node.operands[index]);
    }
    character(')');
  }

  constexpr void statement(ArenaId id, bool inlineStatement = false) {
    if (error_ != TextEmitError::None) {
      return;
    }
    if (!validId(id, module_.statementCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const Statement& node = module_.statements[id];
    if (!inlineStatement) {
      indentation();
    }
    emitStatementNode(node, inlineStatement);
    if (!inlineStatement) {
      newline();
    }
  }

  constexpr void emitStatementNode(const Statement& node, bool inlineStatement) {
    switch (node.kind) {
      case StatementKind::Declaration: emitDeclaration(node, inlineStatement); break;
      case StatementKind::Assign: emitAssignment(node, inlineStatement); break;
      case StatementKind::If: emitIf(node); break;
      case StatementKind::For: emitFor(node); break;
      case StatementKind::Call:
        expression(node.expression);
        if (!inlineStatement) {
          character(';');
        }
        break;
      case StatementKind::While: emitWhile(node); break;
      case StatementKind::Loop: emitLoop(node); break;
      case StatementKind::Switch: emitSwitch(node); break;
      case StatementKind::Return: emitReturn(node, inlineStatement); break;
      case StatementKind::TextureStore: emitTextureStore(node, inlineStatement); break;
      default: emitControlStatement(node); break;
    }
  }

  constexpr void emitControlStatement(const Statement& node) {
    switch (node.kind) {
      default: error_ = TextEmitError::InvalidModule; break;
      case StatementKind::Break: text("break;"); break;
      case StatementKind::Continue: text("continue;"); break;
      case StatementKind::Discard:
        text("discard_fragment(); return");
        if (currentReturnType_.kind != TypeKind::Void) {
          text(" {}");
        }
        character(';');
        break;
    }
  }

  constexpr void emitDeclaration(const Statement& node, bool inlineStatement) {
    if (!validId(node.symbolId, module_.symbolCount)) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const Symbol& symbol = module_.symbols[node.symbolId];
    text(symbol.kind == SymbolKind::Var ? "" : "const ");
    type(symbol.type);
    character(' ');
    symbolName(node.symbolId);
    text(" = ");
    expression(node.expression);
    if (!inlineStatement) {
      character(';');
    }
  }

  constexpr void emitAssignment(const Statement& node, bool inlineStatement) {
    expression(node.expression);
    text(" = ");
    expression(node.secondExpression);
    if (!inlineStatement) {
      character(';');
    }
  }

  constexpr void emitIf(const Statement& node) {
    text("if (");
    expression(node.expression);
    text(") {\n");
    ++indent_;
    block(node.firstBody);
    --indent_;
    indentation();
    character('}');
    if (node.firstElseBody != kInvalidArenaId) {
      text(" else {\n");
      ++indent_;
      block(node.firstElseBody);
      --indent_;
      indentation();
      character('}');
    }
  }

  constexpr void emitSwitch(const Statement& node) {
    text("switch (");
    expression(node.expression);
    text(") {\n");
    ++indent_;
    uint16_t count = 0;
    for (ArenaId id = node.firstBody; id != kInvalidArenaId && error_ == TextEmitError::None;
         id = module_.statements[id].next) {
      if (++count > ModuleLimits::kMaxStatements || !validId(id, module_.statementCount) ||
          module_.statements[id].kind != StatementKind::Case) {
        error_ = TextEmitError::InvalidModule;
        break;
      }
      const Statement& clause = module_.statements[id];
      indentation();
      if (clause.expression == kInvalidArenaId) {
        text("default");
      } else {
        text("case ");
        expression(clause.expression);
      }
      text(": {\n");
      ++indent_;
      block(clause.firstBody);
      if (!clause.alwaysTerminates) {
        indentation();
        text("break;\n");
      }
      --indent_;
      indentation();
      text("}\n");
    }
    --indent_;
    indentation();
    character('}');
  }

  constexpr void emitFor(const Statement& node) {
    text("for (");
    statement(node.init, true);
    text("; ");
    expression(node.expression);
    text("; ");
    statement(node.continuing, true);
    text(") {\n");
    ++indent_;
    block(node.firstBody);
    --indent_;
    indentation();
    character('}');
  }

  constexpr void emitWhile(const Statement& node) {
    text("while (");
    expression(node.expression);
    text(") {\n");
    ++indent_;
    block(node.firstBody);
    --indent_;
    indentation();
    character('}');
  }

  constexpr void emitLoop(const Statement& node) {
    text("for (;;) {\n");
    ++indent_;
    block(node.firstBody);
    --indent_;
    indentation();
    character('}');
  }

  constexpr void emitReturn(const Statement& node, bool inlineStatement) {
    text("return");
    if (node.expression != kInvalidArenaId) {
      character(' ');
      expression(node.expression);
    }
    if (!inlineStatement) {
      character(';');
    }
  }

  constexpr void emitTextureStore(const Statement& node, bool inlineStatement) {
    text("donner_msl_texture_store(");
    expression(node.expression);
    text(", ");
    expression(node.secondExpression);
    text(", ");
    expression(node.thirdExpression);
    character(')');
    if (!inlineStatement) {
      character(';');
    }
  }

  constexpr void block(ArenaId first) {
    ArenaId current = first;
    uint16_t count = 0;
    while (current != kInvalidArenaId) {
      if (error_ != TextEmitError::None) {
        return;
      }
      if (count++ >= module_.statementCount || current >= module_.statementCount) {
        error_ = TextEmitError::InvalidArenaReference;
        return;
      }
      statement(current);
      current = module_.statements[current].next;
    }
  }

  constexpr void ioTypeName(uint16_t functionId, bool input) {
    text(input ? "donner_msl_input_" : "donner_msl_output_");
    uintText(functionId);
  }

  constexpr void ioField(uint16_t variableId) {
    text("donner_msl_io_");
    uintText(variableId);
  }

  constexpr bool isVertexIndexBuiltin(BuiltinValue value) const {
    return value == BuiltinValue::VertexIndex || value == BuiltinValue::InstanceIndex;
  }

  constexpr void ioAttribute(const InterfaceVariable& variable, Stage stage, bool input) {
    if (variable.decoration.builtin == BuiltinValue::Position) {
      text(" [[position]]");
    } else if (variable.decoration.location != UINT32_MAX) {
      text(stage == Stage::Vertex && input      ? " [[attribute("
           : stage == Stage::Fragment && !input ? " [[color("
                                                : " [[user(locn");
      uintText(variable.decoration.location);
      text(")");
      if (variable.decoration.flat) {
        text(", flat");
      }
      text("]]");
    } else {
      error_ = TextEmitError::InvalidModule;
    }
  }

  constexpr bool validIoRange(uint16_t first, uint16_t count) {
    if (first > module_.interfaceVariableCount || count > module_.interfaceVariableCount - first) {
      error_ = TextEmitError::InvalidArenaReference;
      return false;
    }
    return true;
  }

  constexpr uint16_t emitIoStruct(uint16_t functionId, bool input) {
    const Function& function = module_.functions[functionId];
    const uint16_t first = input ? function.firstInput : function.firstOutput;
    const uint16_t count = input ? function.inputCount : function.outputCount;
    if (!validIoRange(first, count)) {
      return 0;
    }
    uint16_t fields = 0;
    for (uint16_t i = first; i < first + count; ++i) {
      fields += !isVertexIndexBuiltin(module_.interfaceVariables[i].decoration.builtin);
    }
    if (fields == 0) {
      return 0;
    }
    text("struct ");
    ioTypeName(functionId, input);
    text(" {\n");
    for (uint16_t i = first; i < first + count; ++i) {
      const InterfaceVariable& variable = module_.interfaceVariables[i];
      if (isVertexIndexBuiltin(variable.decoration.builtin)) {
        continue;
      }
      text("  ");
      type(variable.type);
      character(' ');
      ioField(i);
      ioAttribute(variable, function.stage, input);
      text(";\n");
    }
    text("};\n");
    return fields;
  }

  constexpr void emitIoInput(uint16_t variableId) {
    const auto builtin = module_.interfaceVariables[variableId].decoration.builtin;
    if (isVertexIndexBuiltin(builtin)) {
      text(builtin == BuiltinValue::VertexIndex ? "donner_msl_vertex_index"
                                                : "donner_msl_instance_index");
    } else {
      text("donner_msl_inputs.");
      ioField(variableId);
    }
  }

  constexpr void emitGraphicsArguments(const Function& function) {
    forwardingParameters(function.resourceMask);
    for (uint16_t parameter = 0; parameter < function.parameterCount; ++parameter) {
      if (parameter != 0 || function.resourceMask != 0) {
        text(", ");
      }
      const ArenaId symbolId = function.firstParameter + parameter;
      const Symbol& symbol = module_.symbols[symbolId];
      const bool structure = symbol.type.kind == TypeKind::Struct;
      if (structure) {
        type(symbol.type);
        character('{');
      }
      uint16_t count = 0;
      for (uint16_t i = function.firstInput; i < function.firstInput + function.inputCount; ++i) {
        if (module_.interfaceVariables[i].symbol != symbolId) {
          continue;
        }
        if (count++ != 0) {
          text(", ");
        }
        emitIoInput(i);
      }
      if (structure) {
        character('}');
      }
    }
  }

  constexpr void emitGraphicsReturn(const Function& function, uint16_t functionId) {
    if (function.outputCount == 0) {
      return;
    }
    text("  return ");
    ioTypeName(functionId, false);
    character('{');
    for (uint16_t i = 0; i < function.outputCount; ++i) {
      if (i != 0) {
        text(", ");
      }
      text("donner_msl_result");
      const InterfaceVariable& variable = module_.interfaceVariables[function.firstOutput + i];
      if (variable.member != kInvalidArenaId) {
        character('.');
        prefixed("donner_msl_member_", variable.name);
      }
    }
    text("};\n");
  }

  constexpr void emitIndexParameters(const Function& function, bool& comma) {
    for (uint16_t i = function.firstInput; i < function.firstInput + function.inputCount; ++i) {
      if (!isVertexIndexBuiltin(module_.interfaceVariables[i].decoration.builtin)) {
        continue;
      }
      if (comma) {
        text(", ");
      }
      text(module_.interfaceVariables[i].decoration.builtin == BuiltinValue::VertexIndex
               ? "uint donner_msl_vertex_index [[vertex_id]]"
               : "uint donner_msl_instance_index [[instance_id]]");
      comma = true;
    }
  }

  constexpr void emitGraphicsWrapper(uint16_t functionId) {
    const Function& function = module_.functions[functionId];
    const uint16_t inputFields = emitIoStruct(functionId, true);
    const uint16_t outputFields = emitIoStruct(functionId, false);
    if (error_ != TextEmitError::None) {
      return;
    }
    const auto name = module_.name(function.name);
    if (!validName(name)) {
      error_ = TextEmitError::UnsupportedEntryPointName;
      return;
    }
    text(function.stage == Stage::Vertex ? "vertex " : "fragment ");
    if (outputFields != 0) {
      ioTypeName(functionId, false);
    } else {
      text("void");
    }
    character(' ');
    emitEntryPointName(name);
    character('(');
    resourceParameters(true, function.resourceMask);
    bool comma = function.resourceMask != 0;
    if (inputFields != 0) {
      if (comma) {
        text(", ");
      }
      ioTypeName(functionId, true);
      text(" donner_msl_inputs [[stage_in]]");
      comma = true;
    }
    emitIndexParameters(function, comma);
    text(") {\n  ");
    if (outputFields != 0) {
      text("const auto donner_msl_result = ");
    }
    prefixed("donner_msl_function_", function.name);
    character('(');
    emitGraphicsArguments(function);
    text(");\n");
    emitGraphicsReturn(function, functionId);
    text("}\n\n");
  }

  Type currentReturnType_;

  constexpr void emitFunction(uint16_t functionId) {
    if (error_ != TextEmitError::None) {
      return;
    }
    if (functionId >= module_.functionCount) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    const Function& function = module_.functions[functionId];
    const bool entry = function.stage == Stage::Compute;
    if (function.stage != Stage::None && !entry && function.stage != Stage::Vertex &&
        function.stage != Stage::Fragment) {
      error_ = TextEmitError::InvalidModule;
      return;
    }
    currentReturnType_ = function.returnType;
    emitFunctionHead(function, entry);
    resourceParameters(entry, function.resourceMask);
    emitFunctionParameters(function, entry);
    text(") {\n");
    ++indent_;
    block(function.firstStatement);
    --indent_;
    text("}\n");
  }

  constexpr void emitFunctionHead(const Function& function, bool entry) {
    if (entry) {
      const std::string_view name = module_.name(function.name);
      if (!validName(name)) {
        error_ = TextEmitError::UnsupportedEntryPointName;
        return;
      }
      text("kernel void ");
      emitEntryPointName(name);
      text("(");
      return;
    }
    type(function.returnType);
    character(' ');
    prefixed("donner_msl_function_", function.name);
    text("(");
  }

  constexpr void emitFunctionParameters(const Function& function, bool entry) {
    if (!validId(function.firstParameter, module_.symbolCount) && function.parameterCount != 0) {
      error_ = TextEmitError::InvalidArenaReference;
      return;
    }
    for (uint16_t index = 0; index < function.parameterCount; ++index) {
      const ArenaId symbolId = function.firstParameter + index;
      if (symbolId >= module_.symbolCount) {
        error_ = TextEmitError::InvalidArenaReference;
        return;
      }
      if (function.resourceMask != 0 || index != 0) {
        text(", ");
      }
      const Symbol& symbol = module_.symbols[symbolId];
      if ((entry && symbol.builtin != BuiltinValue::GlobalInvocationId) ||
          (function.stage == Stage::None && symbol.builtin != BuiltinValue::None)) {
        error_ = TextEmitError::InvalidModule;
        return;
      }
      type(symbol.type);
      character(' ');
      symbolName(symbolId);
      if (entry) {
        text(" [[thread_position_in_grid]]");
      }
    }
  }
};

}  // namespace detail

/// Emits a deterministic, bounded Metal Shading Language projection of p module.
///
/// @param module Validated parsed WGSL module.
/// @param sink Caller-owned output storage.
constexpr TextEmitResult EmitMsl(const Module& module, TextSink& sink) {
  return detail::MslTextEmitter(module, sink).emit();
}

namespace detail {

/// Writes the WGSL projection of a validated module: its source, one logical line at a time, with
/// `//` comments, surrounding blanks and blank lines removed and every recorded folded expression
/// replaced by its exact value.
class WgslProjector {
public:
  constexpr WgslProjector(const Module& module, TextSink& sink)
      : module_(module), source_(module.source()), sink_(sink) {}

  /// Writes the projection and returns the first error.
  constexpr TextEmitError emit() {
    if (!foldsAreValid()) {
      return TextEmitError::InvalidModule;
    }
    uint32_t cursor = 0;
    while (cursor < source_.size() && error_ == TextEmitError::None) {
      const uint32_t end = lineEnd(cursor);
      emitLine(cursor, end);
      cursor = end + 1;
    }
    return error_;
  }

private:
  static constexpr std::string_view kBlank = " \t\r";

  constexpr SourceSpan foldAt(uint16_t index) const { return module_.foldedConstants[index].span; }

  /// Returns whether the folds named at p index or later include one that starts before p end.
  constexpr bool foldBefore(uint16_t index, uint32_t end) const {
    return index < module_.foldedConstantCount && foldAt(index).begin < end;
  }

  /// Returns whether every recorded fold names an expression and lies in the source, in source
  /// order and disjoint, so that the projection can replace each one.
  constexpr bool foldsAreValid() const {
    if (module_.foldedConstantCount > ModuleLimits::kMaxFoldedConstants) {
      return false;
    }
    uint32_t previousEnd = 0;
    for (uint16_t index = 0; index < module_.foldedConstantCount; ++index) {
      const FoldedConstant& folded = module_.foldedConstants[index];
      if (folded.span.begin < previousEnd || folded.span.end <= folded.span.begin ||
          folded.span.end > source_.size() || folded.expression >= module_.expressionCount) {
        return false;
      }
      previousEnd = folded.span.end;
    }
    return true;
  }

  /// Returns the first newline at or after p position, or the source size.
  constexpr uint32_t newlineFrom(uint32_t position) const {
    const size_t newline = source_.find('\n', position);
    return newline == std::string_view::npos ? static_cast<uint32_t>(source_.size())
                                             : static_cast<uint32_t>(newline);
  }

  /// Returns the newline that ends the logical line starting at p begin. A fold that spans lines
  /// joins them, so the line runs to the first newline after every fold that starts in it.
  constexpr uint32_t lineEnd(uint32_t begin) const {
    uint32_t end = newlineFrom(begin);
    for (uint16_t index = nextFold_; foldBefore(index, end); ++index) {
      if (foldAt(index).end > end) {
        end = newlineFrom(foldAt(index).end);
      }
    }
    return end;
  }

  /// Returns where the content of the logical line [p begin, p end) stops: at its first `//`
  /// outside a fold, or at p end. No fold can follow a comment on its line.
  constexpr uint32_t contentEnd(uint32_t begin, uint32_t end) const {
    uint32_t position = begin;
    for (uint16_t index = nextFold_; position < end; ++index) {
      const bool foldAhead = foldBefore(index, end);
      const uint32_t textEnd = foldAhead ? foldAt(index).begin : end;
      const size_t comment = source_.substr(position, textEnd - position).find("//");
      if (comment != std::string_view::npos) {
        return position + static_cast<uint32_t>(comment);
      }
      if (!foldAhead) {
        return end;
      }
      position = foldAt(index).end;
    }
    return end;
  }

  /// Writes the logical line [p begin, p end) without its comment and surrounding blanks, followed
  /// by a newline, unless nothing remains. A fold starts and ends with a token, so trimming never
  /// cuts into one.
  constexpr void emitLine(uint32_t begin, uint32_t end) {
    const std::string_view content = source_.substr(begin, contentEnd(begin, end) - begin);
    const size_t first = content.find_first_not_of(kBlank);
    if (first != std::string_view::npos) {
      uint32_t position = begin + static_cast<uint32_t>(first);
      const uint32_t stop = begin + static_cast<uint32_t>(content.find_last_not_of(kBlank)) + 1;
      while (position < stop && error_ == TextEmitError::None) {
        const uint32_t textEnd = foldBefore(nextFold_, stop) ? foldAt(nextFold_).begin : stop;
        append(source_.substr(position, textEnd - position));
        position = textEnd;
        if (textEnd < stop) {
          const FoldedConstant& folded = module_.foldedConstants[nextFold_++];
          appendSeparatedValue(folded);
          position = folded.span.end;
        }
      }
      append('\n');
    }
    if (foldBefore(nextFold_, end)) {
      fail(TextEmitError::InvalidModule);
    }
  }

  /// Returns whether p character can continue an identifier or number token.
  static constexpr bool IsWordCharacter(char character) {
    return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9') || character == '_';
  }

  /// Writes the exact value of p folded in place of its source, with a space on each side where the
  /// neighboring source byte could otherwise join the value into one token, as the keyword in
  /// `return-1f*-3f` or `return(1f)/3f` would.
  constexpr void appendSeparatedValue(const FoldedConstant& folded) {
    if (folded.span.begin > 0 && IsWordCharacter(source_[folded.span.begin - 1])) {
      append(' ');
    }
    appendFoldedValue(folded, IsDelimited(folded.span));
    if (folded.span.end < source_.size() && IsWordCharacter(source_[folded.span.end])) {
      append(' ');
    }
  }

  /// Returns whether p span is a whole parenthesized expression or call argument, directly after
  /// `(` or `,` and directly before `)` or `,`. A negative value there needs no parentheses of its
  /// own, so a projection that already wrote them projects to itself.
  constexpr bool IsDelimited(SourceSpan span) const {
    if (span.begin == 0 || span.end >= source_.size()) {
      return false;
    }
    const char before = source_[span.begin - 1];
    const char after = source_[span.end];
    return (before == '(' || before == ',') && (after == ')' || after == ',');
  }

  /// Writes the exact value of p folded: an f32 or abstract-float literal, or a vector construction
  /// of two to four f32 literals. A negative scalar is parenthesized unless p delimited.
  constexpr void appendFoldedValue(const FoldedConstant& folded, bool delimited) {
    const Expression& value = module_.expressions[folded.expression];
    if (value.kind == ExpressionKind::Literal) {
      appendLane(value, !delimited);
      return;
    }
    if (value.kind != ExpressionKind::Construct || value.type.kind != TypeKind::F32 ||
        value.type.lanes < 2 || value.type.lanes > 4 || value.operandCount != value.type.lanes) {
      fail(TextEmitError::InvalidModule);
      return;
    }
    append("vec");
    append(static_cast<char>('0' + value.type.lanes));
    append("<f32>(");
    for (uint8_t lane = 0; lane < value.operandCount && error_ == TextEmitError::None; ++lane) {
      if (lane > 0) {
        append(", ");
      }
      if (value.operands[lane] >= module_.expressionCount) {
        fail(TextEmitError::InvalidModule);
        return;
      }
      appendLane(module_.expressions[value.operands[lane]], true);
    }
    append(')');
  }

  /// Writes one folded lane exactly. A negative f32 value, -0 included, is spelled as a
  /// subtraction from `-0f`: WGSL evaluates it exactly, and this compiler folds it back to the same
  /// literal. An abstract-float lane keeps its abstract type, and its negation folds back to the
  /// same abstract literal. With p parenthesize, a negative value is wrapped in parentheses, so it
  /// keeps its precedence as an operand and cannot join a preceding `-` into `--`.
  constexpr void appendLane(const Expression& lane, bool parenthesize) {
    const bool abstract = lane.type == Type{TypeKind::AbstractFloat};
    const uint64_t bits = uint64_t(lane.payload) | (uint64_t(lane.literalHighBits) << 32);
    const uint64_t sign = abstract ? uint64_t(1) << 63 : uint64_t(1) << 31;
    const FloatText magnitude =
        FormatFloat(bits & ~sign, abstract ? kAbstractFloatFormat : kF32Format);
    if (lane.kind != ExpressionKind::Literal || (!abstract && lane.type != Type{TypeKind::F32}) ||
        !magnitude.valid) {
      fail(TextEmitError::InvalidModule);
      return;
    }
    appendSigned(magnitude.view(),
                 (bits & sign) == 0 ? ""
                 : abstract         ? "-"
                                    : "-0f - ",
                 parenthesize);
  }

  /// Writes p magnitude after p negation, which is empty for a value that is not negative, in
  /// parentheses when p parenthesize and the value is negative.
  constexpr void appendSigned(std::string_view magnitude, std::string_view negation,
                              bool parenthesize) {
    const bool wrapped = !negation.empty() && parenthesize;
    if (wrapped) {
      append('(');
    }
    append(negation);
    append(magnitude);
    if (wrapped) {
      append(')');
    }
  }

  constexpr void append(std::string_view text) {
    if (error_ == TextEmitError::None && !sink_.append(text)) {
      fail(TextEmitError::SinkTooSmall);
    }
  }

  constexpr void append(char character) {
    if (error_ == TextEmitError::None && !sink_.append(character)) {
      fail(TextEmitError::SinkTooSmall);
    }
  }

  constexpr void fail(TextEmitError error) {
    if (error_ == TextEmitError::None) {
      error_ = error;
    }
  }

  const Module& module_;
  std::string_view source_;
  TextSink& sink_;
  uint16_t nextFold_ = 0;  //!< First fold not yet written.
  TextEmitError error_ = TextEmitError::None;
};

}  // namespace detail

/// Writes the validated WGSL projection of p module into p sink.
///
/// The projection is the authored source with every `//` comment, all indentation and every blank
/// line removed, and with every outermost folded f32 or abstract-float expression replaced by its
/// exact value; other token spelling and intra-line spacing are kept, and each remaining line ends
/// with a newline. A browser would otherwise evaluate a folded expression itself, and WGSL lets it
/// compute f32 division to within 2.5 ULP, leaves abstract-float division unbounded and rounds an
/// inexact conversion either way, so it could reach other bits than the MSL and SPIR-V projections
/// carry. A positive f32 value is a hex float such as `0x1.555556p-2f`, a negative one an exact
/// subtraction such as `(-0f - 0x1.800000p1f)`, a vector a construction of those, and a value that
/// is still abstract an abstract hex float such as `0x1.5555555555555p-2`, negated in parentheses
/// when negative. A negative value whose source is a whole parenthesized expression or argument,
/// directly after `(` or `,` and before `)` or `,`, is written without parentheses of its own, so
/// the projection of a projection is unchanged. A value is separated by a space from an adjacent
/// keyword, identifier or number, so a splice never joins two tokens, and a fold that spans lines
/// or holds a comment joins its lines.
/// WGSL has no string literals, so `//` always begins a comment, and the lexer accepts no other
/// comment form. The result parses to the same MSL and SPIR-V bytes and projects to itself, which
/// the compiler tests and the parser fuzzer check.
///
/// @param module Validated parsed WGSL module.
/// @param sink Caller-owned output storage.
constexpr TextEmitResult EmitWgsl(const Module& module, TextSink& sink) {
  sink.clear();
  TextEmitError error = TextEmitError::None;
  if (!module.isValid() || module.sourceByteCount > ModuleLimits::kMaxSourceBytes) {
    error = TextEmitError::InvalidModule;
  } else {
    error = detail::WgslProjector(module, sink).emit();
  }
  if (error != TextEmitError::None) {
    sink.size = 0;
    sink.diagnostic = error;
    return TextEmitResult{error};
  }
  return TextEmitResult{};
}

}  // namespace donner::gpu::shader::wgsl
