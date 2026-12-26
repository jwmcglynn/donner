#pragma once
/// @file

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/FileOffset.h"
#include "donner/base/RcString.h"
#include "donner/base/SmallVector.h"
#include "donner/base/Utils.h"
#include "donner/base/xml/XMLQualifiedName.h"

namespace donner::xml {

// Forward declaration, #include "donner/base/xml/XMLDocument.h"
class XMLDocument;
class XMLSourceStore;

/// Resolved source metadata for one serialized XML attribute.
struct XMLAttributeSourceLocation {
  SourceRange fullRange;   ///< Full serialized attribute range, e.g. `fill="red"`.
  SourceRange valueRange;  ///< Unquoted value range, e.g. `red`.
  char quote = '"';        ///< Quote delimiter used for the value.
};

/// Immutable mapping from projected decoded XML text back to authored source bytes.
class XMLDecodedTextSourceMap {
public:
  /// Map a range entirely in one original XML text chunk.
  /// @param range Half-open decoded byte range.
  /// @return Original source range when the boundaries have exact authored locations.
  std::optional<SourceRange> mapRange(const SourceRange& range) const;

  /// Allocated vector-capacity bytes retained by this mapping, excluding allocator overhead.
  std::size_t retainedCapacityBytes() const;

private:
  friend class XMLNode;

  struct Run {
    std::size_t decodedStart;
    std::size_t decodedEnd;
    std::size_t sourceStart;
    std::size_t sourceEnd;
  };
  struct Chunk {
    std::size_t decodedStart;
    std::size_t decodedEnd;
    std::vector<Run> runs;
  };

  void addChunk(std::string_view source, const std::optional<SourceRange>& authored,
                std::string_view decoded, std::size_t start);
  static void addDecodedRuns(Chunk& chunk, std::string_view raw, std::string_view decoded,
                             std::size_t sourceStart);
  std::optional<SourceRange> mapInsertion(std::size_t offset) const;
  static std::optional<FileOffset> mapBoundary(const Chunk& chunk, std::size_t offset);

  std::vector<Chunk> chunks_;
};

/**
 * Represents an XML node, such as an element, text, or comment, belonging to an
 * \ref donner::xml::XMLDocument. See \ref donner::xml::XMLNode::Type for the node types.
 *
 * Each \ref XMLNode may only belong to a single document, and each document can have only one
 * root. XMLDocument is responsible for managing the lifetime of all elements in the document, by
 * storing a shared pointer to the internal Registry data-store.
 *
 * Data is stored using the Entity Component System (\ref EcsArchitecture) pattern, which is a
 * data-oriented design optimized for fast data access and cache locality, particularly during
 * rendering.
 *
 * XMLDocument and \ref XMLNode provide a facade over the ECS, and surface a familiar Document
 * Object Model (DOM) API to traverse and manipulate the document tree, which is internally stored
 * within Components in the ECS.  This makes \ref XMLNode a thin wrapper around an \ref Entity,
 * making the object lightweight and usable on the stack.
 *
 * An XMLNode does not keep its node alive. A plain XML document keeps every node until the document
 * is destroyed. A document model that is built on the XML tree can free a node that was removed
 * from the tree and that no handle of that model holds. The XMLNode is then invalid: apart from
 * copying, comparing, \ref entityHandle and destruction, using it stops the program with a message.
 * The check compares a version number that repeats after about 4,095 new nodes took the place of
 * the freed one. To use a node after it was removed, hold a handle of the document model. An
 * XMLNode must not be used after its document was destroyed; this is not detected.
 *
 * @see \ref donner::xml::XMLDocument
 * @see \ref EcsArchitecture
 */
class XMLNode {
protected:
  friend class XMLDocument;

  /**
   * Internal constructor to create an XMLNode from an \ref EntityHandle.
   *
   * @param handle EntityHandle to wrap.
   */
  explicit XMLNode(EntityHandle handle);

  /**
   * Create an XMLNode for the root node of a document. This is called internally by
   * \ref donner::xml::XMLDocument.
   */
  static XMLNode CreateDocumentNode(XMLDocument& document);

public:
  /// Node type, use \ref type() to query the value. To create nodes of different types, use the
  /// relevant static method constructor, such as \ref CreateElementNode and \ref CreateCommentNode.
  enum class Type : uint8_t {
    /// Document node, which is the root of the document tree. This is created automatically by
    /// \ref donner::xml::XMLDocument. \ref tagName() and \ref value() are empty.
    Document,
    /// Element node, representing a regular XML tag, such as `<svg>`. \ref tagName() is the tag
    /// name. The parser sets \ref value() to the text of each data child as it reads it, so it
    /// holds the last one.
    /// @see https://www.w3.org/TR/xml/#dt-element
    Element,
    /// Data node, containing verbatim text. \ref value() contains the data, and \ref tagName() is
    /// empty.
    Data,
    /// CDATA node, such as `<![CDATA[ ... ]]>` . \ref value() contains the data, and \ref tagName()
    /// is empty.
    /// @see https://www.w3.org/TR/xml/#sec-cdata-sect
    CData,
    /// Comment node, such as `<!-- ... -->`. \ref value() contains the comment text, and \ref
    /// tagName() is empty.
    /// @see https://www.w3.org/TR/xml/#sec-comments
    Comment,
    /// Document Type Declaration (DTD) node, such as `<!DOCTYPE ...>`. \ref tagName() is empty, and
    /// \ref value() contains the contents of the node.
    /// @see https://www.w3.org/TR/xml/#dtd
    DocType,
    /// Processing Instruction (PI) node, such as `<?php ... ?>`. \ref tagName() is the PI
    /// target, e.g. "php". \ref value() contains the remaining content.
    /// @see https://www.w3.org/TR/xml/#sec-pi
    ProcessingInstruction,
    /// XML Declaration node, such as `<?xml ... ?>`. This is a special case of
    /// \ref donner::xml::XMLNode::Type::ProcessingInstruction with target "xml"; contents are
    /// parsed as attributes. \ref tagName() and \ref value() are empty.
    /// @see https://www.w3.org/TR/xml/#sec-prolog-dtd
    XMLDeclaration,
  };

  /// Ostream output operator.
  friend std::ostream& operator<<(std::ostream& os, const Type& type) {
    switch (type) {
      case Type::Document: return os << "Document";
      case Type::Element: return os << "Element";
      case Type::Data: return os << "Data";
      case Type::CData: return os << "CData";
      case Type::Comment: return os << "Comment";
      case Type::DocType: return os << "DocType";
      case Type::ProcessingInstruction: return os << "ProcessingInstruction";
      case Type::XMLDeclaration: return os << "XMLDeclaration";
    }

    UTILS_UNREACHABLE();
  }

  /**
   * Create a new XML node for an element bound to \p document. Note that this does not insert the
   * node into the document tree, to do so call \ref appendChild.
   *
   * @param document Containing document.
   * @param tagName Node tag name, such as "xml" or "svg".
   */
  static XMLNode CreateElementNode(XMLDocument& document, const XMLQualifiedNameRef& tagName);

  /**
   * Create an XML element node facade on an existing entity in \p document.
   *
   * This is used by upper layers that create SVG entities programmatically and later need to
   * insert them into an XML source-backed document. If \p handle already has a TreeComponent, its
   * tag name must match \p tagName.
   *
   * @param document Containing document.
   * @param handle Existing entity to attach XML element identity to.
   * @param tagName Node tag name, such as "xml" or "svg".
   */
  static XMLNode CreateElementNodeOn(XMLDocument& document, EntityHandle handle,
                                     const XMLQualifiedNameRef& tagName);

  /**
   * Create a new XML node for text data bound to \p document, with a given \p value. Note that
   * this does not insert the node into the document tree, to do so call \ref appendChild.
   *
   * @param document Containing document.
   * @param value Node value, such as "Hello, world!".
   */
  static XMLNode CreateDataNode(XMLDocument& document, const RcStringOrRef& value);

  /**
   * Create a new XML node for a CDATA section bound to \p document, with a given \p value. Note
   * that this does not insert the node into the document tree, to do so call \ref appendChild.
   *
   * This is represented as `<![CDATA[ ... ]]>` in XML.
   *
   * @param document Containing document.
   * @param value Node value, such as "Hello, world!".
   */
  static XMLNode CreateCDataNode(XMLDocument& document, const RcStringOrRef& value);

  /**
   * Create a new XML node for a comment bound to \p document, with a given \p value. Note that this
   * does not insert the node into the document tree, to do so call \ref appendChild.
   *
   * This is represented as `<!-- ... -->` in XML.
   *
   * @param document Containing document.
   * @param value Node value, such as "Hello, world!".
   */
  static XMLNode CreateCommentNode(XMLDocument& document, const RcStringOrRef& value);

  /**
   * Create a new XML node for a document type declaration bound to \p document, with a given \p
   * value. Note that this does not insert the node into the document tree, to do so call \ref
   * appendChild.
   *
   * This is represented as `<!DOCTYPE ...>` in XML.
   *
   * @param document Containing document.
   * @param value Node value, such as `svg`.
   */
  static XMLNode CreateDocTypeNode(XMLDocument& document, const RcStringOrRef& value);

  /**
   * Create a new XML node for a processing instruction bound to \p document, with a given \p
   * target and \p value. Note that this does not insert the node into the document tree, to do so
   * call \ref appendChild.
   *
   * This is represented as `<?php ... ?>` in XML.
   *
   * @param document Containing document.
   * @param target Processing instruction target, such as "php".
   * @param value Processing instruction value, such as "echo 'Hello, world!';".
   */
  static XMLNode CreateProcessingInstructionNode(XMLDocument& document, const RcStringOrRef& target,
                                                 const RcStringOrRef& value);

  /**
   * Create a new XML node for an XML declaration bound to \p document. Note that this does not
   * insert the node into the document tree, to do so call \ref appendChild.
   *
   * This is represented as `<?xml ... ?>` in XML.
   *
   * Contents of the declaration are accessible through the attribute getters/setters.
   *
   * @param document Containing document.
   */
  static XMLNode CreateXMLDeclarationNode(XMLDocument& document);

  /**
   * Try to cast to an XMLNode from a raw \ref Entity. This is a checked cast, and will return \c
   * std::nullopt if the entity is not an XML node.
   *
   * @param entity Entity to cast.
   */
  static std::optional<XMLNode> TryCast(EntityHandle entity);

  /// Create another reference to the same XMLNode.
  XMLNode(const XMLNode& other);

  /// Move constructor.
  XMLNode(XMLNode&& other) noexcept;

  /// Destructor.
  ~XMLNode() noexcept = default;

  /// Create another reference to the same XMLNode.
  XMLNode& operator=(const XMLNode& other);

  /// Move assignment operator.
  XMLNode& operator=(XMLNode&& other) noexcept;

  /// Get the type of this node.
  Type type() const;

  /// Get the XML qualified tag name for this node.
  const XMLQualifiedName& tagName() const UTILS_LIFETIME_BOUND;

  /// Get the underlying \ref EntityHandle, for advanced use-cases that require direct access to the
  /// ECS.
  EntityHandle entityHandle() const { return handle_; }

  /**
   * Get the value of this node, which depends on the node type. For nodes without a value, this
   * will return \c std::nullopt.
   */
  std::optional<RcString> value() const;

  /**
   * Set the value of this node.
   */
  void setValue(const RcStringOrRef& value);

  /**
   * Returns true if the element has an attribute with the given name.
   *
   * @param name Name of the attribute to check.
   * @return true if the attribute exists, false otherwise.
   */
  bool hasAttribute(const XMLQualifiedNameRef& name) const;

  /**
   * Get the value of an attribute, if it exists.
   *
   * @param name Name of the attribute to get.
   * @return The value of the attribute, or \c std::nullopt if the attribute does not exist.
   */
  std::optional<RcString> getAttribute(const XMLQualifiedNameRef& name) const;

  /**
   * Get the location of this node in the input string.
   *
   * For example, for the following XML:
   * ```xml
   * <root>
   *   <child>Hello, world!</child>
   * </root>
   * ```
   *
   * The SourceRange for the `child` element should contain the substring
   * `<child>Hello, world!</child>`
   *
   * Characters that are inserted at the edge of a text node belong to it. A node that is inserted
   * there does not.
   *
   * @return Start and end offsets of the node in the input string, or \c std::nullopt if source
   * locations are not available.
   */
  std::optional<SourceRange> getNodeLocation() const;

  /**
   * Get this node's opening tag/source prefix location.
   *
   * For an element this is the opening tag, e.g. `<rect fill="red">` or `<rect/>`.
   * For text-like nodes this is the fixed source prefix, e.g. `<!--` for comments.
   *
   * @return Resolved source range, or \c std::nullopt if unavailable.
   */
  std::optional<SourceRange> getOpeningTagLocation() const;

  /**
   * Get this node's closing tag/source suffix location.
   *
   * For an element this is the closing tag, e.g. `</text>`. For text-like nodes this is the fixed
   * source suffix, e.g. `-->` for comments.
   *
   * @return Resolved source range, or \c std::nullopt if unavailable.
   */
  std::optional<SourceRange> getClosingTagLocation() const;

  /**
   * Get this node's value source location.
   *
   * For a data node this is the raw PCDATA span. For comments, CDATA, doctype, and processing
   * instructions this excludes the XML delimiters. For an element it is the text that its value
   * comes from, without child nodes that were inserted next to it.
   *
   * @return Resolved source range, or \c std::nullopt if unavailable.
   */
  std::optional<SourceRange> getValueLocation() const;

  /**
   * Get the location of an attribute in the input string.
   *
   * For example, for the following XML:
   * ```xml
   * <root>
   *   <child attr="Hello, world!">
   * </root>
   * ```
   *
   * The SourceRange for the `attr` attribute should contain the substring `attr="Hello,
   * world!"`
   *
   * @param xmlInput Input string to get the attribute location in.
   * @param name Name of the attribute to get the location for.
   * @return Offset of the attribute in the input string, or \c std::nullopt if the attribute does
   * not exist.
   */
  std::optional<SourceRange> getAttributeLocation(std::string_view xmlInput,
                                                  const XMLQualifiedNameRef& name) const;

  /**
   * Get resolved source metadata for an attribute.
   *
   * @param name Name of the attribute to locate.
   * @return Resolved source metadata, or \c std::nullopt if unavailable.
   */
  std::optional<XMLAttributeSourceLocation> getAttributeSourceLocation(
      const XMLQualifiedNameRef& name) const;

  /**
   * Map a half-open byte range in an attribute's decoded value to its original source.
   *
   * @param name Attribute to map.
   * @param decodedRange Byte range in the decoded attribute value.
   * @return Original source range, or nullopt when the range cannot be mapped exactly.
   */
  std::optional<SourceRange> mapDecodedAttributeRange(const XMLQualifiedNameRef& name,
                                                      const SourceRange& decodedRange) const;

  /**
   * Map a half-open byte range in a text or CDATA node's decoded value to source.
   *
   * @param decodedRange Byte range in the decoded node value.
   * @return Original source range, or nullopt when it cannot be mapped exactly.
   */
  std::optional<SourceRange> mapDecodedTextRange(const SourceRange& decodedRange) const;

  /**
   * Map a range within text projected onto this element from its original XML text children.
   *
   * @param decodedText Complete projected text, as seen by the consumer.
   * @param decodedRange Half-open byte range within the projected text.
   * @return Original source range, or nullopt if the range cannot be mapped exactly.
   */
  std::optional<SourceRange> mapProjectedTextRange(std::string_view decodedText,
                                                   const SourceRange& decodedRange) const;

  /// Count authored and decoded bytes inspected when building an attribute source map.
  /// @param name Attribute whose source mapping cost is requested.
  /// @return Byte work if the source and decoded value are available.
  std::optional<std::size_t> decodedAttributeSourceWork(const XMLQualifiedNameRef& name) const;

  /// Index the authored offsets of one decoded attribute for repeated lookups.
  /// @param name Attribute whose source and decoded value are indexed.
  /// @return Source map when the attribute has authored source.
  std::optional<XMLDecodedTextSourceMap> decodedAttributeSourceMap(
      const XMLQualifiedNameRef& name) const;

  /// Index the exact authored locations of this element's projected text for repeated lookups.
  /// @param decodedText Complete projected value from the consumer, in decoded byte order.
  /// @return Source map when the element and its original text projection agree.
  std::optional<XMLDecodedTextSourceMap> decodedTextSourceMap(std::string_view decodedText) const;

  /**
   * Store source metadata for an attribute using the document source store.
   *
   * If the node is not source-backed, any existing attribute metadata for \p name is cleared.
   *
   * @param name Name of the attribute to update.
   * @param fullRange Full serialized attribute range.
   * @param valueRange Unquoted value range.
   * @param quote Quote delimiter used for the value.
   */
  void setAttributeSourceLocation(const XMLQualifiedNameRef& name, SourceRange fullRange,
                                  SourceRange valueRange, char quote);

  /**
   * Clear source metadata for an attribute.
   *
   * @param name Name of the attribute to clear.
   */
  void clearAttributeSourceLocation(const XMLQualifiedNameRef& name);

  /// Get the list of attributes for this element.
  SmallVector<XMLQualifiedNameRef, 10> attributes() const;

  /**
   * Get the namespace URI of an attribute prefix, if it exists.
   *
   * @param prefix Prefix of the attribute to get the namespace URI for.
   * @return The URI of the prefix, or \c std::nullopt if the prefix does not exist.
   */
  std::optional<RcString> getNamespaceUri(const RcString& prefix) const;

  /**
   * Set the value of an XML attribute, adding the attribute if it does not exist.
   *
   * This API only stores the name and value strings, and does not parse them. To parse
   * presentation attributes, use the upper-layer API: \ref donner::svg::SVGElement::setAttribute.
   *
   * @param name Name of the attribute to set.
   * @param value New value to set.
   */
  void setAttribute(const XMLQualifiedNameRef& name, std::string_view value);

  /**
   * Remove an attribute and clear its source metadata.
   *
   * @param name Name of the attribute to remove.
   */
  void removeAttribute(const XMLQualifiedNameRef& name);

  /**
   * Get this element's parent, if it exists.
   *
   * Reports nothing when this is the document root, when this node has not been inserted into the
   * document tree, and when the enclosing node is not part of the authored XML document (see
   * \ref firstChild) - in that last case this reports nothing rather than skipping outward to the
   * nearest enclosing authored node.
   *
   * @return The parent element, or \c std::nullopt if there is no authored parent.
   */
  std::optional<XMLNode> parentElement() const;

  /**
   * Get the first child of this element that is part of the XML document, if it exists.
   *
   * The document tree also holds nodes the XML layer never created: content the renderer
   * synthesizes while drawing a reference such as `<use>`, and elements created through the SVG DOM
   * that have not been projected into the document yet. Those are not part of the authored XML
   * document, so neither this accessor nor the other tree accessors ever return one.
   *
   * @return The first child element, or \c std::nullopt if the element has no XML children.
   */
  std::optional<XMLNode> firstChild() const;

  /**
   * Get the last child of this element that is part of the XML document, if it exists. See
   * \ref firstChild for which nodes are left out.
   *
   * @return The last child element, or \c std::nullopt if the element has no XML children.
   */
  std::optional<XMLNode> lastChild() const;

  /**
   * Get the previous sibling of this element that is part of the XML document, if it exists. See
   * \ref firstChild for which nodes are left out.
   *
   * @return The previous sibling element, or \c std::nullopt if the element has no previous XML
   * sibling.
   */
  std::optional<XMLNode> previousSibling() const;

  /**
   * Get the next sibling of this element that is part of the XML document, if it exists. See
   * \ref firstChild for which nodes are left out.
   *
   * @return The next sibling element, or \c std::nullopt if the element has no next XML sibling.
   */
  std::optional<XMLNode> nextSibling() const;

  /**
   * Insert \p newNode as a child, before \p referenceNode. If \p referenceNode is std::nullopt,
   * append the child.
   *
   * If \p newNode is already in the tree, it is first removed from its parent. However, if
   * inserting the child will create a cycle, the behavior is undefined.
   *
   * If a document model is built on this document, it also reads the inserted node and its
   * descendants once they are part of the document.
   *
   * @param newNode New node to insert.
   * @param referenceNode A child of this node to insert \p newNode before, or \c std::nullopt. Must
   * be a child of the current node.
   */
  void insertBefore(const XMLNode& newNode, std::optional<XMLNode> referenceNode);

  /**
   * Append \p child as a child of the current node.
   *
   * If child is already in the tree, it is first removed from its parent. However, if inserting
   * the child will create a cycle, the behavior is undefined.
   *
   * If a document model is built on this document, it also reads the appended node and its
   * descendants once they are part of the document.
   *
   * @param child Node to append.
   */
  void appendChild(const XMLNode& child);

  /**
   * Replace \p oldChild with \p newChild in the tree, removing \p oldChild and inserting \p
   * newChild in its place.
   *
   * If \p newChild is already in the tree, it is first removed from its parent. However, if
   * inserting the child will create a cycle, the behavior is undefined.
   *
   * If a document model is built on this document, it also reads the new child and its descendants
   * once they are part of the document.
   *
   * @param newChild New child to insert.
   * @param oldChild Old child to remove, must be a child of the current node.
   */
  void replaceChild(const XMLNode& newChild, const XMLNode& oldChild);

  /**
   * Remove \p child from this node.
   *
   * @param child Child to remove, must be a child of the current node.
   */
  void removeChild(const XMLNode& child);

  /**
   * Remove this node from its parent, if it has one. Has no effect if this has no parent.
   */
  void remove();

  /// Internal projection removal after a consumer captures a non-element child. Text nodes retain
  /// source provenance for incremental reconciliation; ordinary tree edits use remove().
  void removeForProjection();

  /// Internal version of \ref insertBefore for \ref XMLDocument, which returns the mutation to its
  /// caller instead of reporting it through
  /// \ref donner::components::TreeMutationContext::directChange. A document model does not see the
  /// change unless the caller applies that mutation.
  void insertBeforeWithoutReport(const XMLNode& newNode, std::optional<XMLNode> referenceNode);

  /// \ref appendChild without a report, see \ref insertBeforeWithoutReport.
  void appendChildWithoutReport(const XMLNode& child);

  /// \ref replaceChild without a report, see \ref insertBeforeWithoutReport.
  void replaceChildWithoutReport(const XMLNode& newChild, const XMLNode& oldChild);

  /// Owning value and current source span for one deliberately projected-out text child.
  struct ProjectedTextChild {
    Type type;          ///< Data or CDATA.
    RcString value;     ///< Captured decoded text.
    std::size_t start;  ///< Inclusive current source offset, without nodes inserted next to it.
    std::size_t end;    ///< Exclusive current source offset, without nodes inserted next to it.
  };

  /// Return current projected-out text snapshots, ordered by source. They remain valid even
  /// after the original node is collected. Tree/value mutations invalidate matching provenance.
  [[nodiscard]] std::vector<ProjectedTextChild> projectedTextChildren() const;

  /// One piece of the direct text of an element, see \ref replaceDirectText.
  struct DirectTextPiece {
    RcString value;                  ///< Decoded text.
    std::size_t elementsBefore = 0;  ///< Number of child elements before this piece.
  };

  /**
   * Replace the text and CDATA children of this element. Other children stay where they are. The
   * new text is left out if it would exceed the tree-node limit of the document. A document model
   * writes its own text with this, so the change is not reported to it.
   *
   * @param pieces New text in document order. A piece is inserted directly before the child element
   *   that follows it.
   * @return The new text nodes, in document order.
   */
  std::vector<XMLNode> replaceDirectText(std::span<const DirectTextPiece> pieces);

  /**
   * Get the source offset of where this node starts in the XML document source (if this node was
   * instantiated by \ref XMLParser). See \ref getNodeLocation for text nodes.
   */
  std::optional<FileOffset> sourceStartOffset() const;

  /**
   * Set the source offset of where this node starts in the XML document source.
   *
   * @param offset Offset in the source document, in characters from the start.
   */
  void setSourceStartOffset(FileOffset offset);

  /**
   * Get the source offset of where this node ends in the XML document source (if this node was
   * instantiated by \ref XMLParser). See \ref getNodeLocation for text nodes.
   */
  std::optional<FileOffset> sourceEndOffset() const;

  /**
   * Set the source offset of where this node ends in the XML document source.
   *
   * @param offset Offset in the source document, in characters from the start.
   */
  void setSourceEndOffset(FileOffset offset);

  /**
   * Store this node's opening tag/source prefix location.
   *
   * @param range Opening tag/source prefix range.
   */
  void setOpeningTagLocation(SourceRange range);

  /// Clear this node's opening tag/source prefix location.
  void clearOpeningTagLocation();

  /**
   * Store this node's closing tag/source suffix location.
   *
   * @param range Closing tag/source suffix range.
   */
  void setClosingTagLocation(SourceRange range);

  /// Clear this node's closing tag/source suffix location.
  void clearClosingTagLocation();

  /**
   * Store this node's value source location.
   *
   * @param range Value source range.
   */
  void setValueLocation(SourceRange range);

  /// Clear this node's value source location.
  void clearValueLocation();

  /**
   * Clear this node's source location and invalidate any backing source anchors.
   *
   * This is used when a source-backed node is detached from the document so stale callers cannot
   * resolve the removed node to a collapsed range at the deletion point.
   */
  void clearSourceLocation();

  /**
   * Serialize this node to an XML string.
   *
   * Produces a normalized XML representation suitable for programmatically-created nodes
   * (e.g. nodes created by canvas tools that have no original source location). This
   * function does **not** preserve original author whitespace.
   *
   * Serialization rules per node type:
   * - `Element` → `<tagName attr="val">children</tagName>`, or `<tagName .../>` when childless.
   * - `Data` → text content with `<`, `>`, and `&` escaped.
   * - `CData` → `<![CDATA[content]]>`.
   * - `Comment` → `<!--content-->`.
   * - `DocType` → `<!DOCTYPE content>`.
   * - `ProcessingInstruction` → `<?name content?>`.
   * - `XMLDeclaration` → `<?xml attributes?>`.
   *
   * Attribute values are escaped via \ref donner::xml::EscapeAttributeValue. If an attribute
   * value cannot be represented in well-formed XML (e.g. it contains NUL bytes), it is
   * omitted from the output. Data text that cannot be represented in well-formed XML is written
   * unescaped.
   *
   * When \p prettyPrint is set and an element has at least one element child, every child,
   * including text, is written on its own line indented by `indentLevel + 1` levels (2 spaces
   * per level). An element whose children are all text-like is written inline.
   *
   * @param indentLevel Current indentation depth; each level adds 2 spaces of leading whitespace.
   * @param prettyPrint Whether to insert indentation whitespace between child elements.
   * @return The serialized XML string.
   */
  RcString serializeToString(int indentLevel = 0, bool prettyPrint = true) const;

  /**
   * Returns true if the two XMLNode handles reference the same node.
   */
  bool operator==(const XMLNode& other) const { return handle_ == other.handle_; }

  /**
   * Returns true if the two XMLNode handles reference different nodes.
   */
  bool operator!=(const XMLNode& other) const { return handle_ != other.handle_; }

protected:
  /**
   * Create an Entity for a node of \p type.
   *
   * @param registry Registry to create the node on.
   * @param type Type of node to create.
   * @param tagName Tag name of the node to create. This is only used for some types, for other
   * nodes pass an empty string.
   */
  static Entity CreateEntity(Registry& registry, Type type,
                             const XMLQualifiedNameRef& tagName = "");

  /// The underlying entity. Stops the program if the node was freed.
  EntityHandle liveHandle() const;

  /// Get the underlying ECS Registry, which holds all data for the document, for advanced use.
  Registry& registry() const { return *handle_.registry(); }

  /**
   * Convert an Entity to an EntityHandle, for advanced use.
   *
   * @param entity Entity to convert.
   */
  EntityHandle toHandle(Entity entity) const { return EntityHandle(registry(), entity); }

  /**
   * Wrap an Entity resolved by a tree accessor, for advanced use.
   *
   * @param entity Entity to wrap, or \c entt::null.
   * @return The wrapped node, or \c std::nullopt for \c entt::null.
   */
  std::optional<XMLNode> toOptionalNode(Entity entity) const;

  /// The underlying ECS Entity for this element, which holds all data.
  std::optional<XMLDecodedTextSourceMap> attachedDecodedTextSourceMap(
      std::string_view source, std::string_view decodedText) const;
  std::optional<XMLDecodedTextSourceMap> projectedDecodedTextSourceMap(
      const XMLSourceStore& store, std::string_view decodedText) const;

  EntityHandle handle_;
};

}  // namespace donner::xml
