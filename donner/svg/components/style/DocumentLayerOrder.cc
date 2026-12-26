#include "donner/svg/components/style/DocumentLayerOrder.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <span>
#include <utility>
#include <vector>

#include "donner/base/VectorMap.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/resources/StylesheetImportLoader.h"

#if defined(__clang__) && defined(__APPLE__) && defined(__OPTIMIZE__)
#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer) && \
    !__has_feature(undefined_behavior_sanitizer)
#define DONNER_APPLE_LAYER_BUILD_MINSIZE 1
#endif
#endif

#if defined(DONNER_APPLE_LAYER_BUILD_MINSIZE)
#pragma clang attribute push(__attribute__((minsize)), apply_to = function)
#endif

namespace donner::svg::components {
namespace {

constexpr css::LayerId kRoot = 0;
constexpr css::LayerId kRefused = css::kUnlayered;
constexpr std::size_t kMaximumDocumentLayers = 16384;

bool HasAuthorLayers(const StylesheetComponent& sheet) {
  return sheet.stylesheet.layers() ||
         std::ranges::any_of(sheet.importedStylesheets,
                             [](const css::Stylesheet& imported) { return imported.layers(); });
}

Entity NextTreeNode(const Registry& registry, Entity root, Entity current) {
  auto* node = registry.try_get<donner::components::TreeComponent>(current);
  if (!node) {
    return entt::null;
  }
  if (node->firstChild() != entt::null) {
    return node->firstChild();
  }
  while (current != root && node->nextSibling() == entt::null) {
    current = node->parent();
    node = &registry.get<donner::components::TreeComponent>(current);
  }
  return current == root ? Entity(entt::null) : node->nextSibling();
}

Entity TopmostTreeAncestor(const Registry& registry, Entity entity) {
  Entity current = entity;
  while (const auto* node = registry.try_get<donner::components::TreeComponent>(current)) {
    if (node->parent() == entt::null ||
        !registry.all_of<donner::components::TreeComponent>(node->parent())) {
      break;
    }
    current = node->parent();
  }
  return current;
}

std::vector<Entity> SheetOrder(const Registry& registry) {
  const auto view = registry.view<const StylesheetComponent>();
  const auto* context = registry.ctx().find<SVGDocumentContext>();
  if (!context || !registry.all_of<donner::components::TreeComponent>(context->rootEntity)) {
    return std::vector<Entity>(view.begin(), view.end());
  }
  std::vector<Entity> result;
  const Entity root = TopmostTreeAncestor(registry, context->rootEntity);
  for (Entity current = root; current != entt::null && result.size() != view.size();
       current = NextTreeNode(registry, root, current)) {
    if (view.contains(current)) {
      result.push_back(current);
    }
  }
  return result;
}

bool ValidLayerNodes(std::span<const css::LayerNode> nodes) {
  if (nodes.size() > css::Stylesheet::kMaximumLayers) {
    return false;
  }
  std::array<std::uint8_t, css::Stylesheet::kMaximumLayers> depths;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const auto parent = nodes[i].parent;
    if (parent == css::kUnlayered) {
      depths[i] = 1;
    } else {
      if (parent >= i || depths[parent] >= css::Stylesheet::kMaximumLayerDepth) {
        return false;
      }
      depths[i] = static_cast<std::uint8_t>(depths[parent] + 1);
    }
  }
  return true;
}

bool ValidLayerEvents(const css::StylesheetLayers& syntax, std::size_t importCount) {
  if (syntax.events.size() > css::parser::RuleParser::kMaximumComponentValues) {
    return false;
  }
  std::size_t nextImport = 0;
  for (const auto& event : syntax.events) {
    switch (event.kind) {
      case css::LayerEvent::Kind::Import:
        if (event.index != nextImport || nextImport >= importCount) {
          return false;
        }
        ++nextImport;
        break;
      case css::LayerEvent::Kind::Statement:
      case css::LayerEvent::Kind::Block:
        if (event.index >= syntax.nodes.size()) {
          return false;
        }
        break;
      default: return false;
    }
  }
  return nextImport == importCount;
}

bool ValidFontFaceLayers(const css::Stylesheet& sheet, const css::StylesheetLayers& syntax) {
  return syntax.fontFaceLayers.empty() ||
         (syntax.fontFaceLayers.size() == sheet.fontFaces().size() &&
          std::ranges::all_of(syntax.fontFaceLayers, [&](css::LayerId layer) {
            return layer == css::kUnlayered || layer < syntax.nodes.size();
          }));
}

bool ValidLayerMetadata(const css::Stylesheet& sheet, const css::StylesheetLayers& syntax) {
  return ValidLayerNodes(syntax.nodes) && ValidLayerEvents(syntax, sheet.imports().size()) &&
         ValidFontFaceLayers(sheet, syntax) &&
         std::ranges::all_of(sheet.imports(), [&](const css::ImportRule& import) {
           return import.layer == css::kUnlayered || import.layer < syntax.nodes.size();
         });
}

struct LayerNode {
  css::LayerId firstChild = kRefused;
  css::LayerId lastChild = kRefused;
  css::LayerId nextSibling = kRefused;
  std::uint16_t rank = 0;
  std::uint16_t depth = 0;
};

struct SheetLayers {
  css::LayerId base;
  bool allowsImports = true;
  std::vector<css::LayerId> bySheetId;
};

struct ImportLinks {
  explicit ImportLinks(const StylesheetComponent& root) : root(root) {
    if (!build()) {
      childCount = 0;
      valid = false;
    }
  }

  bool addLink(std::size_t i, std::span<std::uint8_t> depths, std::size_t count) {
    const auto& origin = root.importOrigins[i];
    const auto parent = origin.parentEntry.value_or(count);
    if (parent <= i || (origin.parentEntry && parent >= count)) {
      return false;  // The loader's flattened order is always children before parents.
    }
    const std::size_t depth = parent == count ? 1 : depths[parent] + 1;
    if (depth > StylesheetImportBudget::kMaximumDepth) {
      return false;
    }
    depths[i] = static_cast<std::uint8_t>(depth);
    const auto& parentSheet = parent == count ? root.stylesheet : root.importedStylesheets[parent];
    if (origin.importIndex >= parentSheet.imports().size()) {
      return false;
    }
    const Key key(parent, origin.importIndex);
    auto* end = children.data() + childCount;
    auto* position = children.data() + locate(key);
    if (position != end && childKey(*position) == key) {
      return false;
    }
    std::move_backward(position, end, end + 1);
    *position = static_cast<std::uint8_t>(i);
    ++childCount;
    return true;
  }

  bool build() {
    const std::size_t count = root.importedStylesheets.size();
    if (root.importOrigins.size() != count || count > StylesheetImportBudget::kMaximumImports) {
      return false;
    }
    std::array<std::uint8_t, StylesheetImportBudget::kMaximumImports> depths;
    for (std::size_t i = count; i != 0;) {
      if (!addLink(--i, depths, count)) {
        return false;
      }
    }
    return true;
  }

  std::optional<std::size_t> child(std::size_t parent, std::size_t position) const {
    const Key key(parent, position);
    const auto found = locate(key);
    return found != childCount && childKey(children[found]) == key
               ? std::optional<std::size_t>(children[found])
               : std::nullopt;
  }

  const StylesheetComponent& root;
  bool valid = true;

private:
  using Key = std::pair<std::size_t, std::size_t>;

  Key childKey(std::uint8_t child) const {
    const auto& origin = root.importOrigins[child];
    return {origin.parentEntry.value_or(root.importedStylesheets.size()), origin.importIndex};
  }

  std::size_t locate(const Key& key) const {
    const auto* begin = children.data();
    const auto* found = std::lower_bound(
        begin, begin + childCount, key,
        [&](std::uint8_t child, const Key& sought) { return childKey(child) < sought; });
    return static_cast<std::size_t>(found - begin);
  }

  // Each checked index names an existing flattened import. Sorting the bounded index array
  // avoids owning a second copy of the provenance and keeps lookup logarithmic.
  static_assert(StylesheetImportBudget::kMaximumImports <= 256);
  std::array<std::uint8_t, StylesheetImportBudget::kMaximumImports> children;
  std::size_t childCount = 0;
};

}  // namespace

struct DocumentLayerOrder::Data {
  std::size_t findOrCreateSheet(const css::Stylesheet* sheet) {
    auto [it, inserted] = sheets.tryEmplace(sheet);
    return static_cast<std::size_t>(it - sheets.begin());
  }

  css::LayerId append(css::LayerId parent, const RcString& name) {
    const auto id = static_cast<css::LayerId>(nodes.size());
    auto& previous = nodes[parent];
    if (previous.lastChild == kRefused) {
      previous.firstChild = id;
    } else {
      nodes[previous.lastChild].nextSibling = id;
    }
    previous.lastChild = id;
    nodes.push_back({.depth = static_cast<std::uint16_t>(previous.depth + 1)});
    if (!name.empty()) {
      names.tryEmplace(std::pair(parent, name), id);
    }
    return id;
  }

  void adoptExistingPath(const css::StylesheetLayers& syntax, SheetLayers& sheet,
                         std::span<const css::LayerId> path, css::LayerId& parent,
                         std::size_t& length) {
    // Named segments may have been established by a different sheet occurrence.
    while (length > 0) {
      const auto& name = syntax.nodes[path[length - 1]].name;
      if (name.empty()) {
        break;
      }
      const auto* existing = names.find(std::pair(parent, name));
      if (existing == names.end()) {
        break;
      }
      parent = existing->second;
      sheet.bySheetId[path[--length]] = parent;
    }
  }

  css::LayerId declare(const css::StylesheetLayers& syntax, SheetLayers& sheet,
                       css::LayerId local) {
    if (local == css::kUnlayered) {
      return sheet.base;
    }
    if (sheet.base == kRefused || sheet.bySheetId[local] != kRefused) {
      return sheet.bySheetId[local];
    }
    std::array<css::LayerId, css::Stylesheet::kMaximumLayerDepth> path;
    std::size_t length = 0;
    css::LayerId cursor = local;
    while (cursor != css::kUnlayered && sheet.bySheetId[cursor] == kRefused) {
      path[length++] = cursor;
      cursor = syntax.nodes[cursor].parent;
    }
    css::LayerId parent = cursor == css::kUnlayered ? sheet.base : sheet.bySheetId[cursor];
    adoptExistingPath(syntax, sheet, path, parent, length);
    if (length > kMaximumDocumentLayers + 1 - nodes.size() ||
        length + nodes[parent].depth > css::Stylesheet::kMaximumLayerDepth) {
      refused = true;
      return kRefused;
    }
    while (length > 0) {
      const auto segment = path[--length];
      parent = append(parent, syntax.nodes[segment].name);
      sheet.bySheetId[segment] = parent;
    }
    return parent;
  }

  void visitImport(const css::Stylesheet& sheet, const css::StylesheetLayers* syntax,
                   std::size_t mappingIndex, const ImportLinks& links, std::size_t occurrence,
                   std::size_t position) {
    const auto local = sheet.imports()[position].layer;
    const auto target = syntax ? declare(*syntax, sheets.begin()[mappingIndex].second, local)
                               : sheets.begin()[mappingIndex].second.base;
    // An applicable import establishes its layer at this point even if the URL failed to load.
    if (const auto child = links.child(occurrence, position)) {
      visit(links, *child, target);
    }
  }

  void visit(const ImportLinks& links, std::size_t occurrence, css::LayerId base) {
    const auto& imports = links.root.importedStylesheets;
    const auto& sheet = occurrence == imports.size() ? links.root.stylesheet : imports[occurrence];
    const auto* syntax = sheet.layers();
    const std::size_t mappingIndex = findOrCreateSheet(&sheet);
    if (base == kRefused || (syntax && !ValidLayerMetadata(sheet, *syntax))) {
      refused = true;
      sheets.begin()[mappingIndex].second.base = kRefused;
      return;
    }
    sheets.begin()[mappingIndex].second.base = base;
    if (!syntax) {
      for (std::size_t i = 0; i < sheet.imports().size(); ++i) {
        visitImport(sheet, nullptr, mappingIndex, links, occurrence, i);
      }
      return;
    }
    sheets.begin()[mappingIndex].second.bySheetId.resize(syntax->nodes.size(), kRefused);
    for (const auto& event : syntax->events) {
      if (event.kind == css::LayerEvent::Kind::Import) {
        visitImport(sheet, syntax, mappingIndex, links, occurrence, event.index);
      } else {
        declare(*syntax, sheets.begin()[mappingIndex].second,
                static_cast<css::LayerId>(event.index));
      }
    }
  }

  void assignRanks(css::LayerId parent, std::uint16_t& rank) {
    auto& node = nodes[parent];
    for (auto child = node.firstChild; child != kRefused; child = nodes[child].nextSibling) {
      assignRanks(child, rank);
    }
    node.rank = ++rank;
  }

  void visitRoot(const StylesheetComponent& sheet) {
    const ImportLinks links(sheet);
    if (links.valid) {
      for (const auto& imported : sheet.importedStylesheets) {
        // An unreachable occurrence cannot contribute even its unlayered declarations.
        const std::size_t index = findOrCreateSheet(&imported);
        sheets.begin()[index].second.base = kRefused;
      }
    } else {
      refused = true;
      const std::size_t index = findOrCreateSheet(&sheet.stylesheet);
      sheets.begin()[index].second.allowsImports = false;
    }
    visit(links, sheet.importedStylesheets.size(), kRoot);
  }

  void freezeRanks() {
    std::uint16_t rank = 0;
    assignRanks(kRoot, rank);
    // Resolve node identities to ranks once. The tree and its name index are not needed on workers.
    const auto rankOf = [&](css::LayerId node) {
      return node == kRefused ? std::uint16_t(0) : nodes[node].rank;
    };
    rootRank = rankOf(kRoot);
    for (auto& [key, sheet] : sheets) {
      sheet.base = rankOf(sheet.base);
      std::ranges::transform(sheet.bySheetId, sheet.bySheetId.begin(), rankOf);
    }
    names = {};
    std::vector<LayerNode>().swap(nodes);
  }

  std::vector<LayerNode> nodes{1};
  std::vector<Entity> orderedSheets;
  VectorMap<std::pair<css::LayerId, RcString>, css::LayerId> names;
  VectorMap<const css::Stylesheet*, SheetLayers> sheets;
  std::uint16_t rootRank = 0;
  bool refused = false;
};

DocumentLayerOrder::DocumentLayerOrder() : data_(std::make_unique<Data>()) {}
DocumentLayerOrder::~DocumentLayerOrder() = default;

std::unique_ptr<DocumentLayerOrder> DocumentLayerOrder::Build(const Registry& registry) {
  const auto view = registry.view<const StylesheetComponent>();
  const auto usesLayers = [&](Entity entity) {
    const auto& sheet = view.get<const StylesheetComponent>(entity);
    return !sheet.isUserAgentStylesheet && sheet.isActive() &&
           (sheet.isDocumentLinkedStylesheet || HasSvgNamespace(registry, entity)) &&
           HasAuthorLayers(sheet);
  };
  const bool hasAnyLayers = std::ranges::any_of(view, usesLayers);
  if (!hasAnyLayers && view.size() <= 1) {
    return nullptr;
  }
  std::unique_ptr<DocumentLayerOrder> order(new DocumentLayerOrder());
  auto& sheets = order->data_->orderedSheets;
  sheets = SheetOrder(registry);
  if (!hasAnyLayers) {
    return order;
  }
  if (std::ranges::none_of(sheets, usesLayers)) {
    // Only detached sheets use layers. Preserve connected sheets in document order.
    return order;
  }
  for (Entity entity : sheets) {
    if (usesLayers(entity)) {
      order->data_->visitRoot(view.get<const StylesheetComponent>(entity));
    }
  }
  order->data_->freezeRanks();
  return order;
}

#if defined(DONNER_APPLE_LAYER_BUILD_MINSIZE)
#pragma clang attribute pop
#undef DONNER_APPLE_LAYER_BUILD_MINSIZE
#endif

bool DocumentLayerOrder::allowsImportsOf(const css::Stylesheet& sheet) const {
  const auto* found = data_->sheets.find(&sheet);
  return found == data_->sheets.end() || found->second.allowsImports;
}

bool DocumentLayerOrder::hasRanks() const {
  return data_->rootRank != 0;
}

DocumentLayerOrder::SheetRanks DocumentLayerOrder::ranksFor(const css::Stylesheet& sheet) const {
  const auto* found = data_->sheets.find(&sheet);
  if (found == data_->sheets.end()) {
    return {data_->rootRank, {}};
  }
  return {found->second.base, found->second.bySheetId};
}

std::vector<Entity> DocumentLayerOrder::StylesheetsInDocumentOrder(const Registry& registry) {
  return SheetOrder(registry);
}

std::span<const Entity> DocumentLayerOrder::stylesheets() const {
  return data_->orderedSheets;
}

void DocumentLayerOrder::reportRefusal(ParseWarningSink& warnings) const {
  if (data_->refused) {
    warnings.add([] {
      return ParseDiagnostic::Warning("CSS document cascade layer metadata was refused",
                                      FileOffset::Offset(0));
    });
  }
}

}  // namespace donner::svg::components
