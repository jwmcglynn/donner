#include "donner/svg/renderer/AnimationAttributes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/base/StringUtils.h"
#include "donner/base/Utils.h"
#include "donner/base/parser/LengthParser.h"
#include "donner/base/parser/NumberParser.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/PreserveAspectRatioComponent.h"
#include "donner/svg/components/animation/AnimatedValuesComponent.h"
#include "donner/svg/components/animation/AnimationNumericAttributes.h"
#include "donner/svg/components/animation/AnimationResourceBudget.h"
#include "donner/svg/components/animation/AnimationValueMath.h"
#include "donner/svg/components/filter/FilterComponent.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/layout/SymbolComponent.h"
#include "donner/svg/components/layout/ViewBoxComponent.h"
#include "donner/svg/components/paint/ClipPathComponent.h"
#include "donner/svg/components/paint/GradientComponent.h"
#include "donner/svg/components/paint/LinearGradientComponent.h"
#include "donner/svg/components/paint/MarkerComponent.h"
#include "donner/svg/components/paint/MaskComponent.h"
#include "donner/svg/components/paint/PatternComponent.h"
#include "donner/svg/components/paint/RadialGradientComponent.h"
#include "donner/svg/components/paint/StopComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextInvalidation.h"
#include "donner/svg/components/text/TextPathComponent.h"
#include "donner/svg/components/text/TextPositioningComponent.h"
#include "donner/svg/parser/AngleParser.h"
#include "donner/svg/parser/Number2dParser.h"
#include "donner/svg/parser/PathParser.h"
#include "donner/svg/parser/PreserveAspectRatioParser.h"
#include "donner/svg/parser/ViewBoxParser.h"

namespace donner::svg::components {
namespace {

struct AttributeRestoreContext {
  AnimationResourceBudget budget;
};

template <typename Component>
Component InitialComponent(const Component& current) {
  if constexpr (std::is_same_v<Component, FEFuncComponent>) {
    return Component(current.channel);
  } else if constexpr (std::is_same_v<Component, LightSourceComponent>) {
    return Component(current.type);
  } else {
    return Component{};
  }
}

enum class AttributeRestoreMode { Restore, Reset };

class RestoreCallback {
public:
  using DispatchFn = void (*)(void*, Registry*, Entity, AttributeRestoreMode);

  RestoreCallback() = default;
  RestoreCallback(void* state, DispatchFn fn) noexcept : state_(state), fn_(fn) {}
  RestoreCallback(const RestoreCallback&) = delete;
  RestoreCallback& operator=(const RestoreCallback&) = delete;
  RestoreCallback(RestoreCallback&& other) noexcept
      : state_(std::exchange(other.state_, nullptr)), fn_(std::exchange(other.fn_, nullptr)) {}
  RestoreCallback& operator=(RestoreCallback&& other) noexcept {
    if (this != &other) {
      reset();
      state_ = std::exchange(other.state_, nullptr);
      fn_ = std::exchange(other.fn_, nullptr);
    }
    return *this;
  }
  ~RestoreCallback() { reset(); }

  void operator()(Registry& registry, Entity entity, AttributeRestoreMode mode) const {
    if (fn_) {
      fn_(state_, &registry, entity, mode);
    }
  }

private:
  void reset() noexcept {
    if (fn_) {
      fn_(state_, nullptr, entt::null, AttributeRestoreMode::Restore);
      state_ = nullptr;
      fn_ = nullptr;
    }
  }

  void* state_ = nullptr;
  DispatchFn fn_ = nullptr;
};

struct AttributeRestore {
  std::optional<RcString> source;
  RestoreCallback restore;
};

struct AnimationAttributeBackup {
  AnimationAttributeBackup() = default;
  AnimationAttributeBackup(const AnimationAttributeBackup&) = delete;
  AnimationAttributeBackup& operator=(const AnimationAttributeBackup&) = delete;
  AnimationAttributeBackup(AnimationAttributeBackup&&) noexcept = default;
  AnimationAttributeBackup& operator=(AnimationAttributeBackup&&) noexcept = default;

  std::vector<std::pair<std::string, AttributeRestore>> fields;

  bool contains(std::string_view name) const {
    return std::any_of(fields.begin(), fields.end(),
                       [name](const auto& entry) { return entry.first == name; });
  }
};

std::optional<RcString> SourceAttribute(Registry& registry, Entity entity, std::string_view name) {
  const auto* attributes = registry.try_get<donner::components::AttributesComponent>(entity);
  return attributes ? attributes->getAttribute(xml::XMLQualifiedNameRef(name)) : std::nullopt;
}

template <typename Value>
std::size_t RetainedValueBytes(const Value& value) {
  if constexpr (std::is_same_v<Value, RcString>) {
    return sizeof(Value) + value.size();
  } else if constexpr (std::is_same_v<Value, FilterInput>) {
    const auto* named = std::get_if<FilterInput::Named>(&value.value);
    return sizeof(Value) + (named ? named->name.size() : 0);
  } else if constexpr (requires { value.retainedBytes(); }) {
    return value.retainedBytes().value_or(AnimationResourceBudget::kMaximumOutputBytes + 1);
  } else if constexpr (requires {
                         value.has_value();
                         *value;
                       }) {
    return sizeof(Value) + (value ? RetainedValueBytes(*value) : 0);
  } else if constexpr (requires {
                         value.capacity();
                         typename Value::value_type;
                       }) {
    return sizeof(Value) + value.capacity() * sizeof(typename Value::value_type);
  } else {
    return sizeof(Value);
  }
}

template <typename Value>
bool PresentationValueMatches(const Value& current, const Value& applied) {
  return current == applied;
}

template <typename Value, std::size_t Size>
bool PresentationValueMatches(const SmallVector<Value, Size>& current,
                              const SmallVector<Value, Size>& applied) {
  return std::equal(current.begin(), current.end(), applied.begin(), applied.end());
}

template <typename Value, PropertyCascade Cascade>
bool PresentationValueMatches(const Property<Value, Cascade>& current,
                              const Property<Value, Cascade>& applied) {
  return current.state == applied.state && current.specificity == applied.specificity &&
         current.get() == applied.get();
}

template <typename Component>
Component* ResolveTargetComponent(Registry& registry, Entity entity, bool create, bool& created) {
  auto* component = registry.try_get<Component>(entity);
  created = component == nullptr;
  if (component != nullptr) {
    return component;
  }
  if constexpr (std::is_default_constructible_v<Component>) {
    return create ? &registry.emplace<Component>(entity) : nullptr;
  }
  return nullptr;
}

template <typename Component, typename State>
void DispatchOverrideRestore(void* raw, Registry* destination, Entity target,
                             AttributeRestoreMode mode) {
  auto* s = static_cast<State*>(raw);
  if (destination == nullptr) {
    delete s;
    return;
  }
  if (auto* comp = destination->try_get<Component>(target);
      comp &&
      (mode == AttributeRestoreMode::Reset || PresentationValueMatches(s->read(*comp), s->value))) {
    if (s->created) {
      destination->remove<Component>(target);
    } else if (mode == AttributeRestoreMode::Reset) {
      s->write(*comp, s->read(InitialComponent(*comp)));
    } else {
      s->write(*comp, s->original);
    }
  }
}

template <typename Component, typename State>
void DispatchSimpleFieldRestore(void* raw, Registry* destination, Entity target,
                                AttributeRestoreMode mode) {
  auto* s = static_cast<State*>(raw);
  if (destination == nullptr) {
    delete s;
    return;
  }
  if (auto* comp = destination->try_get<Component>(target);
      comp && (mode == AttributeRestoreMode::Reset ||
               PresentationValueMatches(comp->*(s->field), s->value))) {
    if (s->created) {
      destination->remove<Component>(target);
    } else if (mode == AttributeRestoreMode::Reset) {
      comp->*(s->field) = InitialComponent(*comp).*(s->field);
    } else {
      comp->*(s->field) = s->original;
    }
  }
}

enum class BackupAction {
  ApplyDirectly,
  RecordAndApply,
};

struct BackupPlan {
  BackupAction action;
  AnimationAttributeBackup* backup = nullptr;
};

UTILS_NOINLINE BackupPlan PlanAttributeBackup(Registry& registry, Entity entity,
                                              std::string_view name) {
  if (registry.ctx().contains<AttributeRestoreContext>()) {
    return {BackupAction::ApplyDirectly, nullptr};
  }
  auto& backup = registry.get_or_emplace<AnimationAttributeBackup>(entity);
  if (backup.contains(name)) {
    return {BackupAction::ApplyDirectly, nullptr};
  }
  return {BackupAction::RecordAndApply, &backup};
}

UTILS_NOINLINE bool ReserveAttributeBackupBudget(Registry& registry, std::size_t retainedBytes) {
  return registry.ctx().get<AnimationResourceBudget>().reserveOutput(retainedBytes);
}

template <typename BaseComponent, typename AnimatedComponent, typename Field>
UTILS_NOINLINE bool SetSeparatedField(Registry& registry, Entity entity,
                                      Field AnimatedComponent::* field,
                                      std::type_identity_t<Field> applied) {
  if (!registry.all_of<BaseComponent>(entity)) {
    return false;
  }
  if (!ReserveAttributeBackupBudget(registry, RetainedValueBytes(applied))) {
    return true;
  }
  registry.get_or_emplace<AnimatedComponent>(entity).*field = std::move(applied);
  return true;
}

template <typename AnimatedComponent, typename Field>
UTILS_NOINLINE bool EmplaceSeparatedField(Registry& registry, Entity entity,
                                          Field AnimatedComponent::* field,
                                          std::type_identity_t<Field> applied) {
  if (!ReserveAttributeBackupBudget(registry, RetainedValueBytes(applied))) {
    return true;
  }
  registry.get_or_emplace<AnimatedComponent>(entity).*field = std::move(applied);
  return true;
}

UTILS_NOINLINE void CommitAttributeBackup(Registry& registry, Entity entity,
                                          AnimationAttributeBackup& backup, std::string_view name,
                                          RestoreCallback callback) {
  backup.fields.emplace_back(
      std::string(name),
      AttributeRestore{SourceAttribute(registry, entity, name), std::move(callback)});
}

template <typename Component, typename Value, typename Read, typename Write>
UTILS_NOINLINE bool OverrideField(Registry& registry, Entity entity, std::string_view name,
                                  const Value& value, Read read, Write write, bool create = false) {
  bool created = false;
  auto* component = ResolveTargetComponent<Component>(registry, entity, create, created);
  if (component == nullptr) {
    return false;
  }
  const BackupPlan plan = PlanAttributeBackup(registry, entity, name);
  if (plan.action == BackupAction::RecordAndApply) {
    const auto& current = read(*component);
    if (!ReserveAttributeBackupBudget(registry,
                                      RetainedValueBytes(current) + RetainedValueBytes(value))) {
      if (created) {
        registry.remove<Component>(entity);
      }
      return true;
    }
    struct State {
      std::decay_t<decltype(current)> original;
      Value value;
      Read read;
      Write write;
      bool created;
    };
    auto* state = new State{current, value, std::move(read), std::move(write), created};
    CommitAttributeBackup(registry, entity, *plan.backup, name,
                          RestoreCallback(state, &DispatchOverrideRestore<Component, State>));
    state->write(*component, state->value);
    return true;
  }
  write(*component, value);
  return true;
}

template <typename Component, typename Field>
UTILS_NOINLINE bool SimpleField(Registry& registry, Entity entity, std::string_view name,
                                Field Component::* field, std::type_identity_t<Field> applied,
                                bool create = false) {
  bool created = false;
  auto* component = ResolveTargetComponent<Component>(registry, entity, create, created);
  if (component == nullptr) {
    return false;
  }
  const BackupPlan plan = PlanAttributeBackup(registry, entity, name);
  if (plan.action == BackupAction::RecordAndApply) {
    const Field& original = component->*field;
    if (!ReserveAttributeBackupBudget(registry,
                                      RetainedValueBytes(original) + RetainedValueBytes(applied))) {
      if (created) {
        registry.remove<Component>(entity);
      }
      return true;
    }
    struct State {
      Field original;
      Field value;
      Field Component::* field;
      bool created;
    };
    auto* state = new State{original, applied, field, created};
    CommitAttributeBackup(registry, entity, *plan.backup, name,
                          RestoreCallback(state, &DispatchSimpleFieldRestore<Component, State>));
  }
  component->*field = std::move(applied);
  return true;
}

std::optional<double> Number(std::string_view value) {
  const auto result = donner::parser::NumberParser::Parse(value);
  if (result.hasError() || result.result().consumedChars != value.size() ||
      !std::isfinite(result.result().number)) {
    return std::nullopt;
  }
  return result.result().number;
}

template <typename Component, typename Field, typename Value, std::size_t N>
UTILS_NOINLINE bool ApplyNamedField(Registry& registry, Entity entity, std::string_view name,
                                    Field Component::* field, std::string_view value,
                                    const std::pair<std::string_view, Value> (&values)[N]) {
  for (const auto& [candidate, parsed] : values) {
    if (candidate == value) {
      return SimpleField(registry, entity, name, field, parsed);
    }
  }
  return true;
}

bool ApplyLinearGradientLength(Registry& registry, Entity entity, std::string_view name,
                               Lengthd length) {
  using Field = std::optional<Lengthd> AnimatedLinearGradientComponent::*;
  static constexpr std::pair<std::string_view, Field> fields[] = {
      {"x1", &AnimatedLinearGradientComponent::x1},
      {"y1", &AnimatedLinearGradientComponent::y1},
      {"x2", &AnimatedLinearGradientComponent::x2},
      {"y2", &AnimatedLinearGradientComponent::y2},
  };
  for (const auto& [fieldName, field] : fields) {
    if (fieldName == name &&
        SetSeparatedField<LinearGradientComponent, AnimatedLinearGradientComponent>(
            registry, entity, field, length)) {
      return true;
    }
  }
  return false;
}

bool ApplyRadialGradientLength(Registry& registry, Entity entity, std::string_view name,
                               Lengthd length) {
  using Field = std::optional<Lengthd> AnimatedRadialGradientComponent::*;
  static constexpr std::pair<std::string_view, Field> fields[] = {
      {"cx", &AnimatedRadialGradientComponent::cx}, {"cy", &AnimatedRadialGradientComponent::cy},
      {"r", &AnimatedRadialGradientComponent::r},   {"fx", &AnimatedRadialGradientComponent::fx},
      {"fy", &AnimatedRadialGradientComponent::fy}, {"fr", &AnimatedRadialGradientComponent::fr},
  };
  for (const auto& [fieldName, field] : fields) {
    if (fieldName == name &&
        SetSeparatedField<RadialGradientComponent, AnimatedRadialGradientComponent>(
            registry, entity, field, length)) {
      return true;
    }
  }
  return false;
}

UTILS_NOINLINE bool ApplyGradientLength(Registry& registry, Entity entity, std::string_view name,
                                        std::string_view value) {
  donner::parser::LengthParser::Options options;
  options.unitOptional = true;
  const auto parsed = donner::parser::LengthParser::Parse(value, options);
  if (parsed.hasError() || parsed.result().consumedChars != value.size()) {
    return false;
  }
  const auto length = parsed.result().length;
  return ApplyLinearGradientLength(registry, entity, name, length) ||
         ApplyRadialGradientLength(registry, entity, name, length);
}

UTILS_NOINLINE bool ApplyFilterNumber(Registry& registry, Entity entity, std::string_view name,
                                      double value) {
  if (name == "dx" && SetSeparatedField<FEOffsetComponent, AnimatedFEOffsetComponent>(
                          registry, entity, &AnimatedFEOffsetComponent::dx, value)) {
    return true;
  }
  if (name == "dy" && SetSeparatedField<FEOffsetComponent, AnimatedFEOffsetComponent>(
                          registry, entity, &AnimatedFEOffsetComponent::dy, value)) {
    return true;
  }
  return VisitAnimationNumberAttribute(registry, entity, name, [&](auto&, auto field) {
    (void)SimpleField(registry, entity, name, field, value);
  });
}

bool ApplyGaussianBlurDeviation(Registry& registry, Entity entity, Vector2d value) {
  if (!registry.all_of<FEGaussianBlurComponent>(entity)) {
    return false;
  }
  if (!ReserveAttributeBackupBudget(registry, sizeof(Vector2d))) {
    return true;
  }
  auto& animated = registry.get_or_emplace<AnimatedFEGaussianBlurComponent>(entity);
  animated.stdDeviationX = value.x;
  animated.stdDeviationY = value.y;
  return true;
}

template <typename Component>
bool ApplyDeviation(Registry& registry, Entity entity, std::string_view name, Vector2d value) {
  return OverrideField<Component>(
      registry, entity, name, value,
      [](const Component& component) {
        return Vector2d(component.stdDeviationX, component.stdDeviationY);
      },
      [](Component& component, Vector2d value) {
        component.stdDeviationX = value.x;
        component.stdDeviationY = value.y;
      });
}

/// Parse an animated number list.
/// @param value Sampled value.
/// @param keepLeading When nonzero, keep at most this many numbers of a longer list without
///   reading the rest; otherwise reject a list over the general animation number cap.
std::optional<std::vector<double>> AnimationNumbers(std::string_view value,
                                                    std::size_t keepLeading = 0) {
  std::vector<double> result;
  value = StringUtils::TrimWhitespace(value);
  while (!value.empty()) {
    if (keepLeading != 0 && result.size() == keepLeading) {
      break;
    }
    const auto parsed = donner::parser::NumberParser::Parse(value);
    if (parsed.hasError() || !std::isfinite(parsed.result().number) ||
        (keepLeading == 0 && result.size() >= AnimationResourceBudget::kMaximumNumbersPerValue)) {
      return std::nullopt;
    }
    result.push_back(parsed.result().number);
    value.remove_prefix(parsed.result().consumedChars);
    value = StringUtils::TrimWhitespace(value);
    if (!value.empty() && value.front() == ',') {
      value = StringUtils::TrimWhitespace(value.substr(1));
    }
  }
  return result.empty() ? std::nullopt : std::optional(std::move(result));
}

UTILS_NOINLINE bool ApplyFilterList(Registry& registry, Entity entity, std::string_view name,
                                    std::string_view value) {
  if (name != "values" && name != "kernelMatrix" && name != "tableValues") {
    return false;
  }
  const auto numbers = AnimationNumbers(value, AnimatedFilterListCapacity(name));
  if (!numbers) {
    return true;
  }
  if (name == "values") {
    (void)SimpleField(registry, entity, name, &FEColorMatrixComponent::values, *numbers);
  }
  if (name == "kernelMatrix") {
    (void)SimpleField(registry, entity, name, &FEConvolveMatrixComponent::kernelMatrix, *numbers);
  }
  if (name == "tableValues") {
    (void)SimpleField(registry, entity, name, &FEFuncComponent::tableValues, *numbers);
  }
  return true;
}

UTILS_NOINLINE bool ApplyFilterPair(Registry& registry, Entity entity, std::string_view name,
                                    std::string_view value) {
  if (name != "baseFrequency" && name != "radius") {
    return false;
  }
  const auto parsed = parser::Number2dParser::Parse(value);
  if (parsed.hasError() || parsed.result().consumedChars != value.size()) {
    return true;
  }
  const Vector2d pair(parsed.result().numberX, parsed.result().numberY);
  if (!std::isfinite(pair.x) || !std::isfinite(pair.y) || pair.x < 0 || pair.y < 0) {
    return true;
  }
  if (name == "baseFrequency") {
    (void)OverrideField<FETurbulenceComponent>(
        registry, entity, name, pair,
        [](const FETurbulenceComponent& c) { return Vector2d(c.baseFrequencyX, c.baseFrequencyY); },
        [](FETurbulenceComponent& c, Vector2d v) {
          c.baseFrequencyX = v.x;
          c.baseFrequencyY = v.y;
        });
  } else {
    (void)OverrideField<FEMorphologyComponent>(
        registry, entity, name, pair,
        [](const FEMorphologyComponent& c) { return Vector2d(c.radiusX, c.radiusY); },
        [](FEMorphologyComponent& c, Vector2d v) {
          c.radiusX = v.x;
          c.radiusY = v.y;
        });
  }
  return true;
}

/// An feConvolveMatrix order together with its over-limit flag, overridden as one value.
struct ConvolveOrder {
  Vector2i order;             //!< Order on each axis.
  bool exceedsLimit = false;  //!< Whether the authored order exceeded the limit.

  bool operator==(const ConvolveOrder&) const = default;
};

/// Override an feConvolveMatrix order with its over-limit flag.
void OverrideConvolveOrder(Registry& registry, Entity entity, std::string_view name,
                           const ConvolveOrder& order) {
  // The over-limit flag belongs to the order, so it is overridden and restored with it.
  (void)OverrideField<FEConvolveMatrixComponent>(
      registry, entity, name, order,
      [](const auto& component) {
        return ConvolveOrder{Vector2i(component.orderX, component.orderY),
                             component.orderExceedsLimit};
      },
      [](auto& component, const ConvolveOrder& value) {
        component.orderX = value.order.x;
        component.orderY = value.order.y;
        component.orderExceedsLimit = value.exceedsLimit;
      });
}

std::optional<int> AnimationInteger(double value, int minimum, int maximum) {
  if (!std::isfinite(value) || value < minimum || value > maximum) {
    return std::nullopt;
  }
  return static_cast<int>(value);
}

/// Apply an animated feConvolveMatrix order of one or two numbers. An order over the limit fails
/// closed, as the parser does for an authored one; other invalid orders are ignored.
void ApplyConvolveOrder(Registry& registry, Entity entity, std::string_view name,
                        const std::vector<double>& numbers) {
  if (numbers.size() > 2) {
    return;
  }
  const auto x = AnimationInteger(numbers.front(), 1, kMaximumFilterConvolveOrder);
  const auto y = AnimationInteger(numbers.back(), 1, kMaximumFilterConvolveOrder);
  if (x && y) {
    OverrideConvolveOrder(registry, entity, name, ConvolveOrder{Vector2i(*x, *y), false});
  } else if ((x ? numbers.back() : numbers.front()) > kMaximumFilterConvolveOrder) {
    const FEConvolveMatrixComponent defaults;
    OverrideConvolveOrder(registry, entity, name,
                          ConvolveOrder{Vector2i(defaults.orderX, defaults.orderY), true});
  }
}

bool ApplyFilterInteger(Registry& registry, Entity entity, std::string_view name,
                        std::string_view value) {
  if (name != "order" && name != "numOctaves" && name != "targetX" && name != "targetY") {
    return false;
  }
  const auto numbers = AnimationNumbers(value);
  if (!numbers) {
    return true;
  }
  if (name == "order") {
    ApplyConvolveOrder(registry, entity, name, *numbers);
    return true;
  }
  if (numbers->size() != 1) {
    return true;
  }
  const auto number = AnimationInteger(numbers->front(), std::numeric_limits<int>::min(),
                                       std::numeric_limits<int>::max());
  if (!number) {
    return true;
  }
  if (name == "numOctaves") {
    return SimpleField(registry, entity, name, &FETurbulenceComponent::numOctaves, *number);
  }
  const auto field =
      name == "targetX" ? &FEConvolveMatrixComponent::targetX : &FEConvolveMatrixComponent::targetY;
  return SimpleField(registry, entity, name, field, *number);
}

bool ApplyFilterBoolean(Registry& registry, Entity entity, std::string_view name,
                        std::string_view value) {
  if (name == "preserveAlpha" && (value == "true" || value == "false")) {
    return SimpleField(registry, entity, name, &FEConvolveMatrixComponent::preserveAlpha,
                       value == "true");
  }
  if (name == "stitchTiles" && (value == "stitch" || value == "noStitch")) {
    return SimpleField(registry, entity, name, &FETurbulenceComponent::stitchTiles,
                       value == "stitch");
  }
  return false;
}

bool ApplyFilterEdgeMode(Registry& registry, Entity entity, std::string_view name,
                         std::string_view value) {
  if (name != "edgeMode") {
    return false;
  }
  using Convolve = FEConvolveMatrixComponent::EdgeMode;
  using Blur = FEGaussianBlurComponent::EdgeMode;
  struct EdgeModeEntry {
    std::string_view keyword;
    Convolve convolve;
    Blur blur;
  };
  static constexpr EdgeModeEntry entries[] = {
      {"none", Convolve::None, Blur::None},
      {"duplicate", Convolve::Duplicate, Blur::Duplicate},
      {"wrap", Convolve::Wrap, Blur::Wrap},
  };
  for (const auto& entry : entries) {
    if (entry.keyword == value) {
      return SimpleField(registry, entity, name, &FEConvolveMatrixComponent::edgeMode,
                         entry.convolve) ||
             SetSeparatedField<FEGaussianBlurComponent, AnimatedFEGaussianBlurComponent>(
                 registry, entity, &AnimatedFEGaussianBlurComponent::edgeMode, entry.blur);
    }
  }
  return true;
}

bool ApplyFilterChannel(Registry& registry, Entity entity, std::string_view name,
                        std::string_view value) {
  if (name != "xChannelSelector" && name != "yChannelSelector") {
    return false;
  }
  using Channel = FEDisplacementMapComponent::Channel;
  const auto field = name == "xChannelSelector" ? &FEDisplacementMapComponent::xChannelSelector
                                                : &FEDisplacementMapComponent::yChannelSelector;
  if (value == "R") {
    return SimpleField(registry, entity, name, field, Channel::R);
  }
  if (value == "G") {
    return SimpleField(registry, entity, name, field, Channel::G);
  }
  if (value == "B") {
    return SimpleField(registry, entity, name, field, Channel::B);
  }
  if (value == "A") {
    return SimpleField(registry, entity, name, field, Channel::A);
  }
  return true;
}

bool IsFilterReferenceAttribute(std::string_view name) {
  return name == "in" || name == "in2" || name == "result";
}

bool ApplyFilterReference(Registry& registry, Entity entity, std::string_view name,
                          std::string_view value) {
  if (!IsFilterReferenceAttribute(name) ||
      !registry.any_of<FilterPrimitiveComponent, FEMergeNodeComponent>(entity)) {
    return false;
  }
  auto* restoration = registry.ctx().find<AttributeRestoreContext>();
  auto& budget = restoration ? restoration->budget : registry.ctx().get<AnimationResourceBudget>();
  if (!budget.reserveOutput(value.size())) {
    return true;
  }
  if (name == "result") {
    return SetSeparatedField<FilterPrimitiveComponent, AnimatedFilterPrimitiveComponent>(
        registry, entity, &AnimatedFilterPrimitiveComponent::result, RcString(value));
  }
  const auto input = FilterInput::FromAttribute(value);
  if (name == "in2") {
    return SetSeparatedField<FilterPrimitiveComponent, AnimatedFilterPrimitiveComponent>(
        registry, entity, &AnimatedFilterPrimitiveComponent::in2, input);
  }
  return SetSeparatedField<FilterPrimitiveComponent, AnimatedFilterPrimitiveComponent>(
             registry, entity, &AnimatedFilterPrimitiveComponent::in, input) ||
         SimpleField(registry, entity, name, &FEMergeNodeComponent::in, input);
}

UTILS_NOINLINE bool ApplyFilterControl(Registry& registry, Entity entity, std::string_view name,
                                       std::string_view value) {
  return ApplyFilterInteger(registry, entity, name, value) ||
         ApplyFilterBoolean(registry, entity, name, value) ||
         ApplyFilterEdgeMode(registry, entity, name, value) ||
         ApplyFilterChannel(registry, entity, name, value) ||
         ApplyFilterReference(registry, entity, name, value);
}

bool ApplyCompositeOperator(Registry& registry, Entity entity, std::string_view name,
                            std::string_view value) {
  if (!registry.all_of<FECompositeComponent>(entity)) {
    return false;
  }
  using Operator = FECompositeComponent::Operator;
  static constexpr std::pair<std::string_view, Operator> values[] = {
      {"over", Operator::Over},
      {"in", Operator::In},
      {"out", Operator::Out},
      {"atop", Operator::Atop},
      {"xor", Operator::Xor},
      {"lighter", Operator::Lighter},
      {"arithmetic", Operator::Arithmetic},
  };
  return ApplyNamedField(registry, entity, name, &FECompositeComponent::op, value, values);
}

bool ApplyMorphologyOperator(Registry& registry, Entity entity, std::string_view name,
                             std::string_view value) {
  if (!registry.all_of<FEMorphologyComponent>(entity)) {
    return false;
  }
  using Operator = FEMorphologyComponent::Operator;
  static constexpr std::pair<std::string_view, Operator> values[] = {
      {"erode", Operator::Erode},
      {"dilate", Operator::Dilate},
  };
  return ApplyNamedField(registry, entity, name, &FEMorphologyComponent::op, value, values);
}

bool ApplyFilterOperator(Registry& registry, Entity entity, std::string_view name,
                         std::string_view value) {
  if (registry.all_of<FECompositeComponent>(entity)) {
    return ApplyCompositeOperator(registry, entity, name, value);
  }
  return ApplyMorphologyOperator(registry, entity, name, value);
}

bool ApplyColorMatrixType(Registry& registry, Entity entity, std::string_view name,
                          std::string_view value) {
  if (!registry.all_of<FEColorMatrixComponent>(entity)) {
    return false;
  }
  using Type = FEColorMatrixComponent::Type;
  static constexpr std::pair<std::string_view, Type> values[] = {
      {"matrix", Type::Matrix},
      {"saturate", Type::Saturate},
      {"hueRotate", Type::HueRotate},
      {"luminanceToAlpha", Type::LuminanceToAlpha},
  };
  return ApplyNamedField(registry, entity, name, &FEColorMatrixComponent::type, value, values);
}

bool ApplyFunctionType(Registry& registry, Entity entity, std::string_view name,
                       std::string_view value) {
  if (!registry.all_of<FEFuncComponent>(entity)) {
    return false;
  }
  using Type = FEFuncComponent::FuncType;
  static constexpr std::pair<std::string_view, Type> values[] = {
      {"identity", Type::Identity}, {"table", Type::Table}, {"discrete", Type::Discrete},
      {"linear", Type::Linear},     {"gamma", Type::Gamma},
  };
  return ApplyNamedField(registry, entity, name, &FEFuncComponent::type, value, values);
}

bool ApplyTurbulenceType(Registry& registry, Entity entity, std::string_view name,
                         std::string_view value) {
  if (!registry.all_of<FETurbulenceComponent>(entity)) {
    return false;
  }
  using Type = FETurbulenceComponent::Type;
  static constexpr std::pair<std::string_view, Type> values[] = {
      {"fractalNoise", Type::FractalNoise},
      {"turbulence", Type::Turbulence},
  };
  return ApplyNamedField(registry, entity, name, &FETurbulenceComponent::type, value, values);
}

bool ApplyFilterType(Registry& registry, Entity entity, std::string_view name,
                     std::string_view value) {
  if (registry.all_of<FEColorMatrixComponent>(entity)) {
    return ApplyColorMatrixType(registry, entity, name, value);
  }
  if (registry.all_of<FEFuncComponent>(entity)) {
    return ApplyFunctionType(registry, entity, name, value);
  }
  return ApplyTurbulenceType(registry, entity, name, value);
}

bool ApplyGradientUnits(Registry& registry, Entity entity, std::string_view value) {
  if (!registry.all_of<GradientComponent>(entity)) {
    return false;
  }
  if (value == "userSpaceOnUse" || value == "objectBoundingBox") {
    return SetSeparatedField<GradientComponent, AnimatedGradientComponent>(
        registry, entity, &AnimatedGradientComponent::gradientUnits,
        value == "userSpaceOnUse" ? GradientUnits::UserSpaceOnUse
                                  : GradientUnits::ObjectBoundingBox);
  }
  return true;
}

bool ApplyGradientSpreadMethod(Registry& registry, Entity entity, std::string_view value) {
  if (!registry.all_of<GradientComponent>(entity)) {
    return false;
  }
  static constexpr std::pair<std::string_view, GradientSpreadMethod> values[] = {
      {"pad", GradientSpreadMethod::Pad},
      {"reflect", GradientSpreadMethod::Reflect},
      {"repeat", GradientSpreadMethod::Repeat},
  };
  for (const auto& [candidate, parsed] : values) {
    if (candidate == value) {
      return SetSeparatedField<GradientComponent, AnimatedGradientComponent>(
          registry, entity, &AnimatedGradientComponent::spreadMethod, parsed);
    }
  }
  return true;
}

bool ApplyBlendMode(Registry& registry, Entity entity, std::string_view name,
                    std::string_view value) {
  if (!registry.all_of<FEBlendComponent>(entity)) {
    return false;
  }
  using Mode = FEBlendComponent::Mode;
  static constexpr std::pair<std::string_view, Mode> values[] = {
      {"normal", Mode::Normal},
      {"multiply", Mode::Multiply},
      {"screen", Mode::Screen},
      {"darken", Mode::Darken},
      {"lighten", Mode::Lighten},
      {"overlay", Mode::Overlay},
      {"color-dodge", Mode::ColorDodge},
      {"color-burn", Mode::ColorBurn},
      {"hard-light", Mode::HardLight},
      {"soft-light", Mode::SoftLight},
      {"difference", Mode::Difference},
      {"exclusion", Mode::Exclusion},
      {"hue", Mode::Hue},
      {"saturation", Mode::Saturation},
      {"color", Mode::Color},
      {"luminosity", Mode::Luminosity},
  };
  return ApplyNamedField(registry, entity, name, &FEBlendComponent::mode, value, values);
}

UTILS_NOINLINE bool ApplyDiscreteAttribute(Registry& registry, Entity entity, std::string_view name,
                                           std::string_view value) {
  if (name == "operator") {
    return ApplyFilterOperator(registry, entity, name, value);
  }
  if (name == "type") {
    return ApplyFilterType(registry, entity, name, value);
  }
  if (name == "gradientUnits") {
    return ApplyGradientUnits(registry, entity, value);
  }
  if (name == "spreadMethod") {
    return ApplyGradientSpreadMethod(registry, entity, value);
  }
  if (name == "mode") {
    return ApplyBlendMode(registry, entity, name, value);
  }
  return false;
}

template <typename BaseComponent, typename AnimatedComponent>
bool ApplyRegionLength(Registry& registry, Entity entity, std::string_view name, Lengthd value) {
  using Field = std::optional<Lengthd> AnimatedComponent::*;
  static constexpr std::pair<std::string_view, Field> fields[] = {
      {"x", &AnimatedComponent::x},
      {"y", &AnimatedComponent::y},
      {"width", &AnimatedComponent::width},
      {"height", &AnimatedComponent::height},
  };
  for (const auto& [fieldName, field] : fields) {
    if (fieldName == name) {
      return SetSeparatedField<BaseComponent, AnimatedComponent>(registry, entity, field, value);
    }
  }
  return false;
}

bool ApplyPatternLength(Registry& registry, Entity entity, std::string_view name, Lengthd value) {
  return ApplyRegionLength<PatternComponent, AnimatedPatternComponent>(registry, entity, name,
                                                                       value);
}

UTILS_NOINLINE bool ApplyLayoutLength(Registry& registry, Entity entity, std::string_view name,
                                      std::string_view value) {
  static constexpr std::array<std::string_view, 5> attributes = {"x", "y", "width", "height",
                                                                 "textLength"};
  if (std::find(attributes.begin(), attributes.end(), name) == attributes.end()) {
    return false;
  }
  const auto lengths = ParseAnimationLengths(value);
  if (!lengths || lengths->size() != 1) {
    return false;
  }
  const Lengthd length = lengths->front();
  if (name == "textLength") {
    return SetSeparatedField<TextComponent, AnimatedTextComponent>(
        registry, entity, &AnimatedTextComponent::textLength, length);
  }
  return ApplyRegionLength<MaskComponent, AnimatedMaskComponent>(registry, entity, name, length) ||
         ApplyRegionLength<FilterComponent, AnimatedFilterComponent>(registry, entity, name,
                                                                     length) ||
         ApplyRegionLength<FilterPrimitiveComponent, AnimatedFilterPrimitiveComponent>(
             registry, entity, name, length) ||
         ApplyPatternLength(registry, entity, name, length);
}

bool ApplyTextRotatePosition(Registry& registry, Entity entity, std::string_view value) {
  if (const auto numbers = AnimationNumbers(value)) {
    SmallVector<double, 1> list;
    for (double number : *numbers) {
      list.push_back(number);
    }
    (void)SetSeparatedField<TextPositioningComponent, AnimatedTextPositioningComponent>(
        registry, entity, &AnimatedTextPositioningComponent::rotateDegrees, std::move(list));
  }
  return true;
}

bool ApplyTextLengthListPosition(Registry& registry, Entity entity, std::string_view name,
                                 std::string_view value) {
  using Field = std::optional<SmallVector<Lengthd, 1>> AnimatedTextPositioningComponent::*;
  static constexpr std::pair<std::string_view, Field> fields[] = {
      {"x", &AnimatedTextPositioningComponent::x},
      {"y", &AnimatedTextPositioningComponent::y},
      {"dx", &AnimatedTextPositioningComponent::dx},
      {"dy", &AnimatedTextPositioningComponent::dy}};
  for (const auto& [fieldName, field] : fields) {
    if (fieldName != name) {
      continue;
    }
    if (const auto lengths = ParseAnimationLengths(value)) {
      SmallVector<Lengthd, 1> list;
      for (Lengthd length : *lengths) {
        list.push_back(length);
      }
      (void)SetSeparatedField<TextPositioningComponent, AnimatedTextPositioningComponent>(
          registry, entity, field, std::move(list));
    }
    return true;
  }
  return false;
}

UTILS_NOINLINE bool ApplyTextPosition(Registry& registry, Entity entity, std::string_view name,
                                      std::string_view value) {
  if (!registry.all_of<TextPositioningComponent>(entity)) {
    return false;
  }
  if (name == "rotate") {
    return ApplyTextRotatePosition(registry, entity, value);
  }
  return ApplyTextLengthListPosition(registry, entity, name, value);
}

bool ApplyTextLengthAdjust(Registry& registry, Entity entity, std::string_view value) {
  if (value == "spacing" || value == "spacingAndGlyphs") {
    return SetSeparatedField<TextComponent, AnimatedTextComponent>(
        registry, entity, &AnimatedTextComponent::lengthAdjust,
        value == "spacing" ? LengthAdjust::Spacing : LengthAdjust::SpacingAndGlyphs);
  }
  return true;
}

UTILS_NOINLINE bool ApplyLayoutEnumeration(Registry& registry, Entity entity, std::string_view name,
                                           std::string_view value) {
  if (name == "lengthAdjust") {
    return ApplyTextLengthAdjust(registry, entity, value);
  }
  if (value != "userSpaceOnUse" && value != "objectBoundingBox") {
    return false;
  }
  const bool user = value == "userSpaceOnUse";
  if (name == "patternUnits") {
    return SetSeparatedField<PatternComponent, AnimatedPatternComponent>(
        registry, entity, &AnimatedPatternComponent::patternUnits,
        user ? PatternUnits::UserSpaceOnUse : PatternUnits::ObjectBoundingBox);
  }
  if (name == "patternContentUnits") {
    return SetSeparatedField<PatternComponent, AnimatedPatternComponent>(
        registry, entity, &AnimatedPatternComponent::patternContentUnits,
        user ? PatternContentUnits::UserSpaceOnUse : PatternContentUnits::ObjectBoundingBox);
  }
  if (name == "filterUnits") {
    return SetSeparatedField<FilterComponent, AnimatedFilterComponent>(
        registry, entity, &AnimatedFilterComponent::filterUnits,
        user ? FilterUnits::UserSpaceOnUse : FilterUnits::ObjectBoundingBox);
  }
  if (name == "primitiveUnits") {
    return SetSeparatedField<FilterComponent, AnimatedFilterComponent>(
        registry, entity, &AnimatedFilterComponent::primitiveUnits,
        user ? PrimitiveUnits::UserSpaceOnUse : PrimitiveUnits::ObjectBoundingBox);
  }
  return false;
}

template <typename BaseComponent, typename AnimatedComponent>
bool ApplyReferenceLength(
    Registry& registry, Entity entity, std::string_view name, std::string_view value,
    std::initializer_list<std::pair<std::string_view, std::optional<Lengthd> AnimatedComponent::*>>
        fields) {
  if (!registry.all_of<BaseComponent>(entity)) {
    return false;
  }
  for (const auto& [fieldName, field] : fields) {
    if (fieldName != name) {
      continue;
    }
    if (const auto length = ParseAnimationLength(name, value)) {
      (void)SetSeparatedField<BaseComponent, AnimatedComponent>(registry, entity, field, *length);
    }
    return true;
  }
  return false;
}

UTILS_NOINLINE bool ApplyViewportReferenceLength(Registry& registry, Entity entity,
                                                 std::string_view name, std::string_view value) {
  return ApplyReferenceLength<MarkerComponent, AnimatedMarkerComponent>(
             registry, entity, name, value,
             {{"markerWidth", &AnimatedMarkerComponent::markerWidth},
              {"markerHeight", &AnimatedMarkerComponent::markerHeight},
              {"refX", &AnimatedMarkerComponent::refX},
              {"refY", &AnimatedMarkerComponent::refY}}) ||
         ApplyReferenceLength<SymbolComponent, AnimatedSymbolComponent>(
             registry, entity, name, value,
             {{"refX", &AnimatedSymbolComponent::refX}, {"refY", &AnimatedSymbolComponent::refY}});
}

bool ApplyMarkerUnits(Registry& registry, Entity entity, std::string_view value) {
  if (value != "strokeWidth" && value != "userSpaceOnUse") {
    return false;
  }
  return SetSeparatedField<MarkerComponent, AnimatedMarkerComponent>(
      registry, entity, &AnimatedMarkerComponent::markerUnits,
      value == "strokeWidth" ? MarkerUnits::StrokeWidth : MarkerUnits::UserSpaceOnUse);
}

bool ApplyMarkerOrientValue(Registry& registry, Entity entity, std::string_view value) {
  if (!registry.all_of<MarkerComponent>(entity)) {
    return false;
  }
  if (value == "auto" || value == "auto-start-reverse") {
    return SetSeparatedField<MarkerComponent, AnimatedMarkerComponent>(
        registry, entity, &AnimatedMarkerComponent::orient,
        value == "auto" ? MarkerOrient::Auto() : MarkerOrient::AutoStartReverse());
  }
  const auto tokens = css::parser::ValueParser::Parse(value);
  if (tokens.size() == 1) {
    const auto angle =
        parser::ParseAngle(tokens.front(), parser::AngleParseOptions::AllowNumbersInDegrees);
    if (angle.hasResult() && std::isfinite(angle.result())) {
      return SetSeparatedField<MarkerComponent, AnimatedMarkerComponent>(
          registry, entity, &AnimatedMarkerComponent::orient,
          MarkerOrient::AngleRadians(angle.result()));
    }
  }
  return true;
}

UTILS_NOINLINE bool ApplyMarkerOrientation(Registry& registry, Entity entity, std::string_view name,
                                           std::string_view value) {
  if (name == "markerUnits") {
    return ApplyMarkerUnits(registry, entity, value);
  }
  return name == "orient" && ApplyMarkerOrientValue(registry, entity, value);
}

bool ApplyMaskOrClipUnits(Registry& registry, Entity entity, std::string_view name,
                          std::string_view value) {
  if (value != "userSpaceOnUse" && value != "objectBoundingBox") {
    return false;
  }
  const bool user = value == "userSpaceOnUse";
  if (name == "maskUnits") {
    return SetSeparatedField<MaskComponent, AnimatedMaskComponent>(
        registry, entity, &AnimatedMaskComponent::maskUnits,
        user ? MaskUnits::UserSpaceOnUse : MaskUnits::ObjectBoundingBox);
  }
  if (name == "maskContentUnits") {
    return SetSeparatedField<MaskComponent, AnimatedMaskComponent>(
        registry, entity, &AnimatedMaskComponent::maskContentUnits,
        user ? MaskContentUnits::UserSpaceOnUse : MaskContentUnits::ObjectBoundingBox);
  }
  if (name == "clipPathUnits") {
    return SetSeparatedField<ClipPathComponent, AnimatedClipPathComponent>(
        registry, entity, &AnimatedClipPathComponent::clipPathUnits,
        user ? ClipPathUnits::UserSpaceOnUse : ClipPathUnits::ObjectBoundingBox);
  }
  return false;
}

bool ApplyTextPathStartOffset(Registry& registry, Entity entity, std::string_view value) {
  const auto lengths = ParseAnimationLengths(value);
  if (!lengths || lengths->size() != 1) {
    return false;
  }
  return SetSeparatedField<TextPathComponent, AnimatedTextPathComponent>(
      registry, entity, &AnimatedTextPathComponent::startOffset, lengths->front());
}

bool ApplyTextPathSide(Registry& registry, Entity entity, std::string_view name,
                       std::string_view value) {
  if (value != "left" && value != "right") {
    return false;
  }
  return SimpleField(registry, entity, name, &TextPathComponent::side,
                     value == "left" ? TextPathSide::Left : TextPathSide::Right);
}

bool ApplyTextPathMethod(Registry& registry, Entity entity, std::string_view name,
                         std::string_view value) {
  if (value != "align" && value != "stretch") {
    return false;
  }
  return SimpleField(registry, entity, name, &TextPathComponent::method,
                     value == "align" ? TextPathMethod::Align : TextPathMethod::Stretch);
}

bool ApplyTextPathSpacing(Registry& registry, Entity entity, std::string_view name,
                          std::string_view value) {
  if (value != "auto" && value != "exact") {
    return false;
  }
  return SimpleField(registry, entity, name, &TextPathComponent::spacing,
                     value == "auto" ? TextPathSpacing::Auto : TextPathSpacing::Exact);
}

bool ApplyTextPathAttribute(Registry& registry, Entity entity, std::string_view name,
                            std::string_view value) {
  if (!registry.all_of<TextPathComponent>(entity)) {
    return false;
  }
  if (name == "startOffset") {
    return ApplyTextPathStartOffset(registry, entity, value);
  }
  if (name == "side") {
    return ApplyTextPathSide(registry, entity, name, value);
  }
  if (name == "method") {
    return ApplyTextPathMethod(registry, entity, name, value);
  }
  if (name == "spacing") {
    return ApplyTextPathSpacing(registry, entity, name, value);
  }
  return false;
}

bool ApplyTextPathGeometry(Registry& registry, Entity entity, std::string_view name,
                           std::string_view value) {
  if (name != "path" || !registry.all_of<TextPathComponent>(entity)) {
    return false;
  }
  auto* restoration = registry.ctx().find<AttributeRestoreContext>();
  auto& budget = restoration ? restoration->budget : registry.ctx().get<AnimationResourceBudget>();
  if (value.size() > AnimationResourceBudget::kMaximumPathValueBytes ||
      !budget.reserveGeometryWork(value.size())) {
    return true;
  }
  auto parsed = parser::PathParser::Parse(value);
  if (parsed.hasError() || parsed.result().empty()) {
    return true;
  }
  std::optional<Path> path(std::move(parsed.result()));
  return OverrideField<TextPathComponent>(
      registry, entity, name, path,
      [](const TextPathComponent& component) -> const auto& { return component.inlinePath; },
      [](TextPathComponent& component, const auto& value) { component.inlinePath = value; });
}

bool IsViewBoxTarget(ElementType type) {
  switch (type) {
    case ElementType::SVG:
    case ElementType::Symbol:
    case ElementType::Marker:
    case ElementType::Pattern:
    case ElementType::View: return true;
    default: return false;
  }
}

bool IsGeometryTarget(ElementType type) {
  switch (type) {
    case ElementType::Circle:
    case ElementType::Ellipse:
    case ElementType::Rect:
    case ElementType::Line:
    case ElementType::Polyline:
    case ElementType::Polygon:
    case ElementType::Path: return true;
    default: return false;
  }
}

bool ApplyViewBoxOverride(Registry& registry, Entity entity, ElementType type,
                          std::string_view value) {
  if (!IsViewBoxTarget(type)) {
    return false;
  }
  const auto parsed = parser::ViewBoxParser::Parse(value);
  if (parsed.hasResult()) {
    (void)EmplaceSeparatedField(registry, entity, &AnimatedViewBoxComponent::viewBox,
                                parsed.result());
  }
  return true;
}

bool ApplyPreserveAspectRatioOverride(Registry& registry, Entity entity, ElementType type,
                                      std::string_view name, std::string_view value) {
  const auto parsed = parser::PreserveAspectRatioParser::Parse(value);
  if (parsed.hasError()) {
    return true;
  }
  if (type == ElementType::FeImage) {
    return SimpleField(registry, entity, name, &FEImageComponent::preserveAspectRatio,
                       parsed.result());
  }
  if (IsViewBoxTarget(type) || type == ElementType::Image) {
    return EmplaceSeparatedField(registry, entity,
                                 &AnimatedPreserveAspectRatioComponent::preserveAspectRatio,
                                 parsed.result());
  }
  return false;
}

bool ApplyViewportGeometry(Registry& registry, Entity entity, std::string_view name,
                           std::string_view value) {
  const auto* type = registry.try_get<ElementTypeComponent>(entity);
  if (!type) {
    return false;
  }
  if (name == "viewBox") {
    return ApplyViewBoxOverride(registry, entity, type->type(), value);
  }
  return name == "preserveAspectRatio" &&
         ApplyPreserveAspectRatioOverride(registry, entity, type->type(), name, value);
}

bool ApplyPathCalibration(Registry& registry, Entity entity, std::string_view name,
                          std::string_view value) {
  const auto* type = registry.try_get<ElementTypeComponent>(entity);
  if (name != "pathLength" || !type || !IsGeometryTarget(type->type())) {
    return false;
  }
  const auto number = Number(value);
  if (number && *number >= 0) {
    (void)EmplaceSeparatedField(registry, entity, &AnimatedPathLengthComponent::value, *number);
    for (const Entity textPath : registry.view<TextPathComponent>()) {
      InvalidateAnimatedText(registry, textPath);
    }
  }
  return true;
}

UTILS_NOINLINE bool ApplyLayoutAttribute(Registry& registry, Entity entity, std::string_view name,
                                         std::string_view value) {
  if (ApplyTextPosition(registry, entity, name, value) ||
      ApplyLayoutLength(registry, entity, name, value) ||
      ApplyLayoutEnumeration(registry, entity, name, value)) {
    return true;
  }
  if (ApplyViewportReferenceLength(registry, entity, name, value) ||
      ApplyMarkerOrientation(registry, entity, name, value) ||
      ApplyMaskOrClipUnits(registry, entity, name, value)) {
    return true;
  }
  return ApplyTextPathAttribute(registry, entity, name, value) ||
         ApplyTextPathGeometry(registry, entity, name, value) ||
         ApplyViewportGeometry(registry, entity, name, value) ||
         ApplyPathCalibration(registry, entity, name, value);
}

bool IsValidNonNegativePair(const Vector2d& pair) {
  return std::isfinite(pair.x) && std::isfinite(pair.y) && pair.x >= 0.0 && pair.y >= 0.0;
}

bool ApplyStdDeviation(Registry& registry, Entity entity, std::string_view name,
                       std::string_view value) {
  if (name != "stdDeviation") {
    return false;
  }
  const auto parsed = parser::Number2dParser::Parse(value);
  if (!parsed.hasResult() || parsed.result().consumedChars != value.size()) {
    return true;
  }
  const Vector2d deviation(parsed.result().numberX, parsed.result().numberY);
  if (!IsValidNonNegativePair(deviation)) {
    return true;
  }
  if (!ApplyGaussianBlurDeviation(registry, entity, deviation)) {
    (void)ApplyDeviation<FEDropShadowComponent>(registry, entity, name, deviation);
  }
  return true;
}

bool ApplyStopOffset(Registry& registry, Entity entity, std::string_view name,
                     std::string_view value) {
  if (name != "offset" || !registry.all_of<StopComponent>(entity)) {
    return false;
  }
  donner::parser::LengthParser::Options options;
  options.unitOptional = true;
  options.limitUnitToPercentage = true;
  const auto parsed = donner::parser::LengthParser::Parse(value, options);
  if (parsed.hasResult() && parsed.result().consumedChars == value.size()) {
    const auto length = parsed.result().length;
    const auto offset = static_cast<float>(std::clamp(
        length.unit == Lengthd::Unit::Percent ? length.value / 100 : length.value, 0.0, 1.0));
    if (SetSeparatedField<StopComponent, AnimatedStopComponent>(
            registry, entity, &AnimatedStopComponent::offset, offset)) {
      registry.remove<ComputedStopComponent>(entity);
    }
  }
  return true;
}

void ApplyAttribute(Registry& registry, Entity entity, std::string_view name,
                    std::string_view value) {
  if (ApplyLayoutAttribute(registry, entity, name, value)) {
    LayoutSystem().invalidate(EntityHandle(registry, entity),
                              /*viewportChanged=*/name == "viewBox");
    InvalidateAnimatedText(registry, entity);
    return;
  }
  if (ApplyFilterControl(registry, entity, name, value) ||
      ApplyDiscreteAttribute(registry, entity, name, value) ||
      ApplyFilterList(registry, entity, name, value) ||
      ApplyFilterPair(registry, entity, name, value)) {
    return;
  }
  if (ApplyGradientLength(registry, entity, name, value) ||
      ApplyStdDeviation(registry, entity, name, value) ||
      ApplyStopOffset(registry, entity, name, value)) {
    return;
  }
  if (auto number = Number(value)) {
    (void)ApplyFilterNumber(registry, entity, name, *number);
  }
}

void InvalidateAllTextPaths(Registry& registry) {
  for (const Entity textPath : registry.view<TextPathComponent>()) {
    InvalidateAnimatedText(registry, textPath);
  }
}

template <typename AnimatedComponent>
void ClearAnimatedComponentPool(Registry& registry, bool viewportChanged = false) {
  for (const Entity entity : registry.view<AnimatedComponent>()) {
    LayoutSystem().invalidate(EntityHandle(registry, entity), viewportChanged);
    InvalidateAnimatedText(registry, entity);
  }
  registry.clear<AnimatedComponent>();
}

void ClearAnimatedStopPool(Registry& registry) {
  for (const Entity entity : registry.view<AnimatedStopComponent>()) {
    registry.remove<ComputedStopComponent>(entity);
  }
  registry.clear<AnimatedStopComponent>();
}

void ClearAnimatedPathLengthPool(Registry& registry) {
  const bool anyPathLengths = !registry.view<AnimatedPathLengthComponent>().empty();
  ClearAnimatedComponentPool<AnimatedPathLengthComponent>(registry);
  if (anyPathLengths) {
    InvalidateAllTextPaths(registry);
  }
}

void ClearAllSeparatedAnimationAttributes(Registry& registry) {
  ClearAnimatedPathLengthPool(registry);
  ClearAnimatedComponentPool<AnimatedPreserveAspectRatioComponent>(registry);
  ClearAnimatedComponentPool<AnimatedViewBoxComponent>(registry, /*viewportChanged=*/true);
  ClearAnimatedComponentPool<AnimatedSymbolComponent>(registry);
  ClearAnimatedComponentPool<AnimatedPatternComponent>(registry);
  ClearAnimatedComponentPool<AnimatedGradientComponent>(registry);
  ClearAnimatedComponentPool<AnimatedLinearGradientComponent>(registry);
  ClearAnimatedComponentPool<AnimatedRadialGradientComponent>(registry);
  ClearAnimatedStopPool(registry);
  ClearAnimatedComponentPool<AnimatedMaskComponent>(registry);
  ClearAnimatedComponentPool<AnimatedClipPathComponent>(registry);
  ClearAnimatedComponentPool<AnimatedMarkerComponent>(registry);
  ClearAnimatedComponentPool<AnimatedFilterComponent>(registry);
  ClearAnimatedComponentPool<AnimatedFilterPrimitiveComponent>(registry);
  ClearAnimatedComponentPool<AnimatedFEGaussianBlurComponent>(registry);
  ClearAnimatedComponentPool<AnimatedFEOffsetComponent>(registry);
  ClearAnimatedComponentPool<AnimatedTextComponent>(registry);
  ClearAnimatedComponentPool<AnimatedTextPositioningComponent>(registry);
  ClearAnimatedComponentPool<AnimatedTextPathComponent>(registry);
}

void ClearEntitySeparatedAnimationAttributes(Registry& registry, Entity entity) {
  const bool hadViewBox = registry.all_of<AnimatedViewBoxComponent>(entity);
  const bool hadPathLength = registry.all_of<AnimatedPathLengthComponent>(entity);
  const bool hadStop = registry.all_of<AnimatedStopComponent>(entity);
  const bool hadAny =
      registry.any_of<AnimatedPathLengthComponent, AnimatedPreserveAspectRatioComponent,
                      AnimatedViewBoxComponent, AnimatedSymbolComponent, AnimatedPatternComponent,
                      AnimatedGradientComponent, AnimatedLinearGradientComponent,
                      AnimatedRadialGradientComponent, AnimatedStopComponent, AnimatedMaskComponent,
                      AnimatedClipPathComponent, AnimatedMarkerComponent, AnimatedFilterComponent,
                      AnimatedFilterPrimitiveComponent, AnimatedFEGaussianBlurComponent,
                      AnimatedFEOffsetComponent, AnimatedTextComponent,
                      AnimatedTextPositioningComponent, AnimatedTextPathComponent>(entity);
  if (!hadAny) {
    return;
  }
  registry.remove<AnimatedPathLengthComponent, AnimatedPreserveAspectRatioComponent,
                  AnimatedViewBoxComponent, AnimatedSymbolComponent, AnimatedPatternComponent,
                  AnimatedGradientComponent, AnimatedLinearGradientComponent,
                  AnimatedRadialGradientComponent, AnimatedStopComponent, AnimatedMaskComponent,
                  AnimatedClipPathComponent, AnimatedMarkerComponent, AnimatedFilterComponent,
                  AnimatedFilterPrimitiveComponent, AnimatedFEGaussianBlurComponent,
                  AnimatedFEOffsetComponent, AnimatedTextComponent,
                  AnimatedTextPositioningComponent, AnimatedTextPathComponent>(entity);
  if (hadStop) {
    registry.remove<ComputedStopComponent>(entity);
  }
  LayoutSystem().invalidate(EntityHandle(registry, entity), hadViewBox);
  InvalidateAnimatedText(registry, entity);
  if (hadPathLength) {
    InvalidateAllTextPaths(registry);
  }
}

struct ChangedAttribute {
  Entity entity;
  std::string name;
  std::optional<RcString> value;
};

void RestoreAttributeBackup(Registry& registry, Entity entity,
                            std::vector<ChangedAttribute>& changed) {
  auto* stored = registry.try_get<AnimationAttributeBackup>(entity);
  if (!stored) {
    return;
  }
  auto backup = std::move(*stored);
  registry.remove<AnimationAttributeBackup>(entity);
  for (const auto& [name, field] : backup.fields) {
    const auto source = SourceAttribute(registry, entity, name);
    if (!source && source != field.source) {
      field.restore(registry, entity, AttributeRestoreMode::Reset);
    } else {
      field.restore(registry, entity, AttributeRestoreMode::Restore);
      if (source != field.source) {
        changed.push_back({entity, name, source});
      }
    }
  }
  LayoutSystem().invalidate(EntityHandle(registry, entity),
                            /*viewportChanged=*/backup.contains("viewBox"));
  InvalidateAnimatedText(registry, entity);
}

void ReapplyChangedBackups(Registry& registry, const std::vector<ChangedAttribute>& changed) {
  if (changed.empty()) {
    return;
  }
  registry.ctx().emplace<AttributeRestoreContext>();
  for (const auto& change : changed) {
    if (change.value && change.value->size() > AnimationResourceBudget::kMaximumSourceBytes) {
      continue;
    }
    const std::string_view value = change.value ? std::string_view(*change.value)
                                                : (change.name == "viewBox" ? "0 0 1 1" : "0");
    ApplyAttribute(registry, change.entity, change.name, value);
  }
  registry.ctx().erase<AttributeRestoreContext>();
}

}  // namespace

void RestoreAnimationAttributes(Registry& registry, Entity target) {
  std::vector<ChangedAttribute> changed;
  if (target != entt::null) {
    ClearEntitySeparatedAnimationAttributes(registry, target);
    RestoreAttributeBackup(registry, target, changed);
  } else {
    ClearAllSeparatedAnimationAttributes(registry);
    for (auto entity : registry.view<AnimationAttributeBackup>()) {
      RestoreAttributeBackup(registry, entity, changed);
    }
  }
  ReapplyChangedBackups(registry, changed);
}

bool ApplyAnimationAttributes(Registry& registry) {
  ClearAllSeparatedAnimationAttributes(registry);
  for (auto [entity, values] : registry.view<AnimatedValuesComponent>().each()) {
    for (const auto& [name, value] : values.overrides) {
      ApplyAttribute(registry, entity, name, value);
      if (registry.ctx().get<AnimationResourceBudget>().rejected()) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace donner::svg::components
