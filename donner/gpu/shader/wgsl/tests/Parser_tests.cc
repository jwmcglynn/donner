#include "donner/gpu/shader/wgsl/Parser.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

#include "donner/gpu/GpuLimits.h"
#include "donner/gpu/shader/programs/GaussianBlurSource.h"

namespace donner::gpu::shader::wgsl {
namespace {

TEST(Parser, ParsesGaussianBlurIntoTheExpectedTypedArenas) {
  constexpr ParseResult parsed = Parse(programs::kGaussianBlurSource.view());
  static_assert(parsed.hasResult());

  EXPECT_EQ(parsed.module.structCount, 1u);
  EXPECT_EQ(parsed.module.bindingCount, 3u);
  EXPECT_EQ(parsed.module.symbolCount, 53u);
  EXPECT_EQ(parsed.module.expressionCount, 514u);
  EXPECT_EQ(parsed.module.statementCount, 81u);
  EXPECT_EQ(parsed.module.functionCount, 5u);
  // The shader keeps at least half of every parser arena free.
  EXPECT_LE(parsed.module.symbolCount * 2, ModuleLimits::kMaxSymbols);
  EXPECT_LE(parsed.module.expressionCount * 2, ModuleLimits::kMaxExpressions);
  EXPECT_LE(parsed.module.statementCount * 2, ModuleLimits::kMaxStatements);
  EXPECT_LE(parsed.module.functionCount * 2, ModuleLimits::kMaxFunctions);

  size_t entry = parsed.module.functionCount;
  for (size_t index = 0; index < parsed.module.functionCount; ++index) {
    if (parsed.module.name(parsed.module.functions[index].name) == "cs_main") {
      entry = index;
    }
  }
  ASSERT_LT(entry, parsed.module.functionCount) << "cs_main is not among the parsed functions";
  EXPECT_EQ(parsed.module.functions[entry].stage, Stage::Compute);
  EXPECT_THAT(parsed.module.functions[entry].workgroupSize, testing::ElementsAre(8u, 8u, 1u));
}

TEST(Parser, RejectsSourceAndArenaBudgetViolations) {
  std::array<char, ModuleLimits::kMaxSourceBytes + 1> tooLarge = {};
  tooLarge.fill(' ');
  EXPECT_EQ(Parse({tooLarge.data(), tooLarge.size()}).diagnostic.code, ErrorCode::SourceTooLarge);

  constexpr std::string_view kNonAscii = "\x80";
  EXPECT_EQ(Parse(kNonAscii).diagnostic.code, ErrorCode::NonAsciiSource);
}

TEST(Parser, EnforcesLiteralAndSemanticRules) {
  constexpr std::string_view kUntypedLiteral = R"(
@compute @workgroup_size(1)
fn cs(@builtin(global_invocation_id) gid: vec3<u32>) { let value = 1; }
)";
  constexpr std::string_view kInvalidReturn = R"(
@compute @workgroup_size(1)
fn cs(@builtin(global_invocation_id) gid: vec3<u32>) -> i32 { return 0i; }
)";
  constexpr std::string_view kDuplicateName = R"(
fn same() {}
fn same() {}
)";
  constexpr std::string_view kConstantDivideByZero = R"(
fn divide() -> i32 { return 1i / 0i; }
)";
  constexpr std::string_view kDynamicDivideIsAccepted = R"(
fn divide(value: i32, denominator: i32) -> i32 { return value / denominator; }
@compute @workgroup_size(1)
fn cs(@builtin(global_invocation_id) gid: vec3<u32>) {}
)";

  EXPECT_EQ(Parse(kUntypedLiteral).diagnostic.code, ErrorCode::None);
  EXPECT_EQ(Parse(kInvalidReturn).diagnostic.code, ErrorCode::InvalidReturn);
  EXPECT_EQ(Parse(kDuplicateName).diagnostic.code, ErrorCode::DuplicateName);
  EXPECT_EQ(Parse(kConstantDivideByZero).diagnostic.code, ErrorCode::InvalidConstantExpression);
  EXPECT_TRUE(Parse(kDynamicDivideIsAccepted).hasResult());
}

TEST(Parser, RoundsFractionalF32LiteralsToRepresentableValues) {
  struct Case {
    const char* source;
    uint32_t bits;
  };
  for (const auto& item : {Case{"fn f() { let value = 8388608.5f; }", 0x4b000000},
                           Case{"fn f() { let value = 4194304.25f; }", 0x4a800000},
                           Case{"fn f() { let value = 4194304.75f; }", 0x4a800002}}) {
    SCOPED_TRACE(item.source);
    const auto result = Parse(item.source);
    ASSERT_EQ(result.diagnostic.code, ErrorCode::None);
    EXPECT_EQ(result.module.expressions[0].payload, item.bits);
  }
}

TEST(Parser, RejectsReversedStaticClampBounds) {
  constexpr std::string_view kReversedScalarBounds = R"(
fn scalar(value: f32) -> f32 { return clamp(value, 1f, 0f); }
)";
  constexpr std::string_view kReversedVectorBounds = R"(
fn vector(value: vec2<f32>) -> vec2<f32> {
  return clamp(value, vec2<f32>(0f, 2f), vec2<f32>(1f, 1f));
}
)";
  constexpr std::string_view kOrderedBounds = R"(
fn scalar(value: f32) -> f32 { return clamp(value, 0f, 1f); }
)";

  EXPECT_EQ(Parse(kReversedScalarBounds).diagnostic.code, ErrorCode::InvalidConstantExpression);
  EXPECT_EQ(Parse(kReversedVectorBounds).diagnostic.code, ErrorCode::InvalidConstantExpression);
  EXPECT_TRUE(Parse(kOrderedBounds).hasResult());
}

TEST(Parser, RejectsStaticVectorArithmeticAndBuiltins) {
  constexpr std::string_view kVectorDivideByZero = R"(
fn vector() -> vec2<f32> { return vec2<f32>(1f, 1f) / vec2<f32>(0f, 0f); }
)";
  constexpr std::string_view kStaticVectorExp = R"(
fn vector() -> vec2<f32> { return exp(vec2<f32>(16777216f, 16777216f)); }
)";

  EXPECT_EQ(Parse(kVectorDivideByZero).diagnostic.code, ErrorCode::InvalidConstantExpression);
  EXPECT_EQ(Parse(kStaticVectorExp).diagnostic.code, ErrorCode::InvalidConstantExpression);
}

TEST(Parser, RejectsReservedDeclarationNames) {
  constexpr std::string_view kKeywordMember = R"(struct S { if: f32, })";
  constexpr std::string_view kKeywordLocal = R"(fn f() { let let = 1i; })";
  constexpr std::string_view kUnderscoreFunction = R"(fn _() {})";
  constexpr std::string_view kDoubleUnderscoreFunction = R"(fn __internal() {})";

  EXPECT_EQ(Parse(kKeywordMember).diagnostic.code, ErrorCode::InvalidIdentifier);
  EXPECT_EQ(Parse(kKeywordLocal).diagnostic.code, ErrorCode::InvalidIdentifier);
  EXPECT_EQ(Parse(kUnderscoreFunction).diagnostic.code, ErrorCode::InvalidIdentifier);
  EXPECT_EQ(Parse(kDoubleUnderscoreFunction).diagnostic.code, ErrorCode::InvalidIdentifier);
}

TEST(Parser, AllowsLocalShadowingOfResourcesWithoutMarkingResourceAccess) {
  constexpr std::string_view kResourceAlias = R"(
@group(0) @binding(0) var input: texture_2d<f32>;
fn helper() -> i32 { let input = 1i; return input; }
)";

  const ParseResult parsed = Parse(kResourceAlias);
  ASSERT_EQ(parsed.diagnostic.code, ErrorCode::None);
  ASSERT_EQ(parsed.module.functionCount, 1u);
  EXPECT_EQ(parsed.module.functions[0].resourceMask, 0u);
}

TEST(Parser, RejectsInvalidModuleDeclarationsAndAttributes) {
  constexpr std::string_view kVectorElementIsNotScalar = R"(
fn f(v: vec2<f32>) { let value = vec2<vec2<f32>>(v); }
)";
  constexpr std::string_view kDuplicateCompute = R"(
@compute @compute @workgroup_size(1)
fn cs(@builtin(global_invocation_id) gid: vec3<u32>) {}
)";
  constexpr std::string_view kDuplicateWorkgroupSize = R"(
@compute @workgroup_size(1) @workgroup_size(1)
fn cs(@builtin(global_invocation_id) gid: vec3<u32>) {}
)";
  constexpr std::string_view kDuplicateBuiltin = R"(
@compute @workgroup_size(1)
fn cs(@builtin(global_invocation_id) @builtin(global_invocation_id) gid: vec3<u32>) {}
)";
  constexpr std::string_view kOverflowingWorkgroupProduct = R"(
@compute @workgroup_size(2147483648, 2147483648, 4)
fn cs(@builtin(global_invocation_id) gid: vec3<u32>) {}
)";
  constexpr std::string_view kEmptyStruct = R"(struct S {})";
  constexpr std::string_view kStructFunctionCollision = R"(
struct S { x: f32, }
fn S() {}
)";
  constexpr std::string_view kBindingFunctionCollision = R"(
@group(0) @binding(0) var value: texture_2d<f32>;
fn value() {}
)";
  constexpr std::string_view kBindingStructCollision = R"(
@group(0) @binding(0) var value: texture_2d<f32>;
struct value { x: f32, }
)";

  EXPECT_EQ(Parse(kVectorElementIsNotScalar).diagnostic.code, ErrorCode::UnknownType);
  EXPECT_EQ(Parse(kDuplicateCompute).diagnostic.code, ErrorCode::InvalidAttribute);
  EXPECT_EQ(Parse(kDuplicateWorkgroupSize).diagnostic.code, ErrorCode::InvalidAttribute);
  EXPECT_EQ(Parse(kDuplicateBuiltin).diagnostic.code, ErrorCode::InvalidAttribute);
  EXPECT_EQ(Parse(kOverflowingWorkgroupProduct).diagnostic.code, ErrorCode::InvalidAttribute);
  EXPECT_EQ(Parse(kEmptyStruct).diagnostic.code, ErrorCode::InvalidLayout);
  EXPECT_EQ(Parse(kStructFunctionCollision).diagnostic.code, ErrorCode::DuplicateName);
  EXPECT_EQ(Parse(kBindingFunctionCollision).diagnostic.code, ErrorCode::DuplicateName);
  EXPECT_EQ(Parse(kBindingStructCollision).diagnostic.code, ErrorCode::DuplicateName);
}

TEST(Parser, RejectsResourceValuesAndModuleNameShadowing) {
  constexpr std::string_view kResourceEquality = R"(
@group(0) @binding(0) var input: texture_2d<f32>;
fn f() { let equal = input == input; }
)";
  constexpr std::string_view kResourceSelect = R"(
@group(0) @binding(0) var input: texture_2d<f32>;
fn f() { let selected = select(input, input, true); }
)";
  constexpr std::string_view kCalleeShadow = R"(
fn f(value: i32) -> i32 { return value; }
fn g() { let f = 1i; let value = f(2i); }
)";

  EXPECT_EQ(Parse(kResourceEquality).diagnostic.code, ErrorCode::TypeMismatch);
  EXPECT_EQ(Parse(kResourceSelect).diagnostic.code, ErrorCode::InvalidCall);
  EXPECT_EQ(Parse(kCalleeShadow).diagnostic.code, ErrorCode::InvalidCall);
}

TEST(Parser, ParsesFixedF32StorageArrays) {
  constexpr std::string_view kStorageArray = R"(
struct Params {
  orderX: i32,
  orderY: i32,
  targetX: i32,
  targetY: i32,
  divisor: f32,
  bias: f32,
  edgeMode: u32,
  preserveAlpha: u32,
  coefficients: array<f32, 25>,
}
@group(0) @binding(2) var<storage, read> params: Params;
fn coefficient(index: i32) -> f32 { return params.coefficients[index]; }
)";
  constexpr ParseResult parsed = Parse(kStorageArray);

  static_assert(parsed.hasResult());
  EXPECT_EQ(parsed.module.bindings[0].kind, BindingKind::ReadOnlyStorage);
  EXPECT_EQ(parsed.module.structs[0].size, 132u);
  EXPECT_EQ(parsed.module.structMembers[8].offset, 32u);
  EXPECT_EQ(parsed.module.structMembers[8].arrayStride, 4u);
  bool hasIndex = false;
  for (uint16_t i = 0; i < parsed.module.expressionCount; ++i) {
    hasIndex |= parsed.module.expressions[i].kind == ExpressionKind::Index;
  }
  EXPECT_TRUE(hasIndex);
}

TEST(Parser, AppliesRuntimeBindingLimitToReadOnlyStorage) {
  static_assert(gpu::kMaxBindings == 32, "The sources below name the cap and the index past it");
  constexpr std::string_view kHighestBinding = R"(
struct Params { coefficients: array<f32, 1>, }
@group(0) @binding(31) var<storage, read> params: Params;
)";
  constexpr std::string_view kBindingPastTheCap = R"(
struct Params { coefficients: array<f32, 1>, }
@group(0) @binding(32) var<storage, read> params: Params;
)";

  EXPECT_EQ(Parse(kHighestBinding).diagnostic.code, ErrorCode::None);
  EXPECT_EQ(Parse(kBindingPastTheCap).diagnostic.code, ErrorCode::InvalidBinding);
}

TEST(Parser, RejectsUnsupportedArrayUsesAndStaticOutOfBoundsIndices) {
  constexpr std::string_view kUniformArray = R"(
struct Params { coefficients: array<f32, 25>, }
@group(0) @binding(0) var<uniform> params: Params;
)";
  constexpr std::string_view kStaticOutOfBounds = R"(
struct Params { coefficients: array<f32, 25>, }
@group(0) @binding(0) var<storage, read> params: Params;
fn coefficient() -> f32 { return params.coefficients[25i]; }
)";
  constexpr std::string_view kNegativeStaticIndex = R"(
struct Params { coefficients: array<f32, 25>, }
@group(0) @binding(0) var<storage, read> params: Params;
fn coefficient() -> f32 { return params.coefficients[-1i]; }
)";
  constexpr std::string_view kLocalArray = R"(
fn f() { var values: array<f32, 25> = array<f32, 25>(); }
)";
  constexpr std::string_view kSwizzledStaticIndex = R"(
struct Params { coefficients: array<f32, 25>, }
@group(0) @binding(0) var<storage, read> params: Params;
fn coefficient() -> f32 { return params.coefficients[vec2<i32>(25i).x]; }
)";

  EXPECT_EQ(Parse(kUniformArray).diagnostic.code, ErrorCode::UnsupportedConstruct);
  EXPECT_EQ(Parse(kStaticOutOfBounds).diagnostic.code, ErrorCode::InvalidConstantExpression);
  EXPECT_EQ(Parse(kNegativeStaticIndex).diagnostic.code, ErrorCode::InvalidConstantExpression);
  EXPECT_EQ(Parse(kLocalArray).diagnostic.code, ErrorCode::None);
  EXPECT_EQ(Parse(kSwizzledStaticIndex).diagnostic.code, ErrorCode::InvalidConstantExpression);
}

TEST(Parser, BoundsLeftAssociativeExpressionTreeDepth) {
  std::string source = "fn f(x: i32) -> i32 { return x";
  for (uint16_t i = 0; i < ModuleLimits::kMaxNesting; ++i) {
    source += " + 1i";
  }
  source += "; }";
  EXPECT_EQ(Parse(source).diagnostic.code, ErrorCode::NestingLimit);
}

TEST(Parser, AllowsFunctionScopeNamesToShadowModuleScopeNames) {
  constexpr std::string_view kShadowAll = R"(
struct Pair { value: f32, }
const kScale: f32 = 2.0;
@group(0) @binding(0) var input_tex: texture_2d<f32>;

fn linear_t(x: f32) -> f32 {
  return x * kScale;
}

fn shadow_with_params(Pair: Pair, kScale: f32, linear_t: f32, input_tex: f32) -> Pair {
  return Pair;
}

fn shadow_with_locals(x: f32) -> f32 {
  let linear_t = linear_t(x);
  let kScale = kScale + 1.0;
  let Pair = Pair(linear_t * kScale);
  let input_tex = Pair.value;
  return input_tex;
}

fn shadow_in_nested_block(x: f32) -> f32 {
  var out = 0.0;
  if (x > 0.0) {
    let linear_t = x + 1.0;
    let kScale = 3.0;
    let Pair = linear_t * kScale;
    out = Pair;
  }
  let p = Pair(linear_t(out) + kScale);
  return p.value;
}

@compute @workgroup_size(1)
fn cs_main(@builtin(global_invocation_id) gid: vec3u) {
  let a = shadow_with_params(Pair(1.0), 2.0, 3.0, 4.0);
  let b = shadow_with_locals(a.value);
  let c = shadow_in_nested_block(b);
  let d = c + f32(gid.x);
}
)";
  const ParseResult parsed = Parse(kShadowAll);
  ASSERT_EQ(parsed.diagnostic.code, ErrorCode::None);
  // shadow_with_params and shadow_with_locals shadow `input_tex`, so they must not record a
  // resource access on binding 0.
  for (uint16_t i = 0; i < parsed.module.functionCount; ++i) {
    const auto& fn = parsed.module.functions[i];
    const auto name = parsed.module.name(fn.name);
    if (name == "shadow_with_params" || name == "shadow_with_locals") {
      EXPECT_EQ(fn.resourceMask, 0u) << name;
    }
  }
}

TEST(Parser, RejectsCallingOrTypingShadowedModuleNamesInScope) {
  constexpr std::string_view kCallShadowedFunction = R"(
fn helper(value: i32) -> i32 { return value; }
fn g() { let helper = 1i; let value = helper(2i); }
)";
  constexpr std::string_view kConstructShadowedStruct = R"(
struct Pair { value: f32, }
fn g() { let Pair = 1.0; let p = Pair(2.0); }
)";
  constexpr std::string_view kTypeShadowedStruct = R"(
struct Pair { value: f32, }
fn g(Pair: f32) { var p: Pair; }
)";

  EXPECT_EQ(Parse(kCallShadowedFunction).diagnostic.code, ErrorCode::InvalidCall);
  EXPECT_EQ(Parse(kConstructShadowedStruct).diagnostic.code, ErrorCode::InvalidCall);
  EXPECT_EQ(Parse(kTypeShadowedStruct).diagnostic.code, ErrorCode::UnknownType);
}

}  // namespace
}  // namespace donner::gpu::shader::wgsl
