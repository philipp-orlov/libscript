// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// JSX: elements, their attributes and children, and what the namespace "JSX" and the options say about them.
#include "expressions.hpp"

#include <algorithm>
#include <limits>

namespace script {
namespace internal {
namespace tsc {

using namespace exprs;

namespace {

/// The values of getJsxReferenceKind.
enum
{
    ReferenceComponent = 0,
    ReferenceFunction = 1,
    ReferenceMixed = 2
};
/// The bits of NodeLinks::jsxFlags.
enum
{
    IntrinsicNamedElement = 1,
    IntrinsicIndexedElement = 2
};

/// "a:b" of a tag or an attribute, or the plain name.
Atom getTextOfJsxName(const Node* name)
{
    return name->kind == Kind::JsxNamespacedName
               ? intern(std::string(str(name->expression->text)) + ":" + std::string(str(name->name->text)))
               : name->text;
}

bool isJsxAutomaticRuntime(const CompilerOptions& o)
{
    return o.jsx == JsxEmit::ReactJSX || o.jsx == JsxEmit::ReactJSXDev;
}

/// Text that is only blanks with a line break in it, and "{}", are no children.
bool isSemanticJsxChild(const Node* child)
{
    if (child->kind == Kind::JsxExpression)
        return child->expression != nullptr;
    return child->kind != Kind::JsxText || child->op != Kind::JsxTextAllWhiteSpaces;
}

PoolVector<Node*> getSemanticJsxChildren(NodeList children)
{
    PoolVector<Node*> result;
    std::copy_if(children.begin(), children.end(), std::back_inserter(result), isSemanticJsxChild);
    return result;
}

Type* intersectTypes(Checker& c, Type* a, Type* b)
{
    return !a ? b : !b ? a : c.getIntersectionType({a, b});
}

Type* getTypeOfFirstParameterOfSignature(Checker& c, Signature* signature)
{
    return signature->parameters.empty() ? c.unknownType : c.getTypeAtPosition(signature, 0);
}

/// "React.createElement" as nodes; null when the text is no entity name.
Node* parseIsolatedEntityName(Checker& c, std::string_view text, const Node* range)
{
    Node* entity = nullptr;
    for (std::size_t at = 0; at <= text.size();) {
        const std::size_t dot = std::min(text.find('.', at), text.size());
        const std::string_view part = text.substr(at, dot - at);
        if (!isIdentifierText(part))
            return nullptr;
        Node* name = makeNode(c, Kind::Identifier, range, nullptr);
        name->text = intern(part);
        if (entity) {
            Node* qualified = makeNode(c, Kind::QualifiedName, range, nullptr);
            qualified->expression = entity;
            qualified->name = name;
            entity->parent = name->parent = qualified;
            entity = qualified;
        } else {
            entity = name;
        }
        at = dot + 1;
    }
    return entity;
}

/// The first name of a factory such as "React.createElement"; null when that is no entity name.
Atom getFirstNameOfFactory(std::string_view factory)
{
    for (std::size_t at = 0; at <= factory.size();) {
        const std::size_t dot = std::min(factory.find('.', at), factory.size());
        if (!isIdentifierText(factory.substr(at, dot - at)))
            return nullptr;
        at = dot + 1;
    }
    return intern(factory.substr(0, factory.find('.')));
}

/// What the JSX factory is looked up as: an enum is no value where the JSX stays as it is.
std::uint32_t getJsxFactoryMeaning(const CompilerOptions& o)
{
    return o.jsx != JsxEmit::Preserve && o.jsx != JsxEmit::ReactNative
               ? std::uint32_t(SymbolFlags::Value)
               : std::uint32_t(SymbolFlags::Value & ~SymbolFlags::Enum);
}

}  // namespace

// ------------------------------------------------------------------ the namespace JSX and the factory ---

/// The name that must be in scope for JSX: "React", or what the options or a comment in the file say.
Atom Checker::getJsxNamespace(const Node* location)
{
    const SourceFile* file = location ? getSourceFileOfNode(location) : nullptr;
    if (file) {
        const bool isFragment = location->kind == Kind::JsxOpeningFragment;
        const std::string& pragma = isFragment ? file->jsxFragPragma : file->jsxPragma;
        if (!pragma.empty())
            if (Atom name = getFirstNameOfFactory(pragma))
                return name;
        if (isFragment && !options.jsxFragmentFactory.empty())
            if (Atom name = getFirstNameOfFactory(options.jsxFragmentFactory))
                return name;
    }
    if (!options.jsxFactory.empty()) {
        if (Atom name = getFirstNameOfFactory(options.jsxFactory))
            return name;
    } else if (!options.reactNamespace.empty()) {
        return intern(options.reactNamespace);
    }
    return intern("React");
}

Node* Checker::getJsxFactoryEntity(const Node* location)
{
    const SourceFile* file = getSourceFileOfNode(location);
    const auto cached = jsxFactoryEntities.find(file);
    if (cached != jsxFactoryEntities.end())
        return cached->second;
    Node* entity = file->jsxPragma.empty() ? nullptr : parseIsolatedEntityName(*this, file->jsxPragma, file->node);
    if (!entity && !options.jsxFactory.empty())
        entity = parseIsolatedEntityName(*this, options.jsxFactory, file->node);
    if (!entity) {
        const bool usesReactNamespace = options.jsxFactory.empty() && !options.reactNamespace.empty();
        entity = parseIsolatedEntityName(
            *this, (usesReactNamespace ? options.reactNamespace : std::string("React")) + ".createElement", file->node);
    }
    return jsxFactoryEntities[file] = entity;
}

namespace {

/// The first element or fragment of a file, in the order of the source.
Node* getFirstJsxNode(Node* node)
{
    if (node->is(Kind::JsxElement) || node->is(Kind::JsxSelfClosingElement) || node->is(Kind::JsxFragment))
        return node;
    Node* first = nullptr;
    forEachChild(node, [&first](Node* child) { return (first = getFirstJsxNode(child)) != nullptr; });
    return first;
}

}  // namespace

/// The module "react/jsx-runtime", which the automatic runtime imports without a word in the source.
Symbol* Checker::getJsxNamespaceContainerForImplicitImport(const Node* location)
{
    const SourceFile* file = location ? getSourceFileOfNode(location) : nullptr;
    if (!file)
        return nullptr;
    const auto cached = jsxImplicitImportContainers.find(file);
    if (cached != jsxImplicitImportContainers.end())
        return cached->second;
    std::string base;
    if (!getJSXImplicitImportBase(options, file, base))
        return nullptr;
    const std::string runtimeImportSpecifier = getJSXRuntimeImport(base, options);
    if (runtimeImportSpecifier.empty())
        return nullptr;
    Symbol* mod = resolveExternalModule(location, runtimeImportSpecifier, nullptr, nullptr);
    if (!mod)
        // The error is reported once in a file, at the first element.
        mod = resolveExternalModule(
            location, runtimeImportSpecifier,
            &Diagnostics::
                This_JSX_tag_requires_the_module_path_0_to_exist_but_none_could_be_found_Make_sure_you_have_types_for_the_appropriate_package_installed,
            getFirstJsxNode(file->node));
    Symbol* result = mod && mod != unknownSymbol ? getMergedSymbol(resolveSymbol(mod)) : nullptr;
    return jsxImplicitImportContainers[file] = result;
}

Symbol* Checker::getJsxNamespaceAt(const Node* location)
{
    const Atom jsx = intern("JSX");
    if (location) {
        auto cached = jsxNamespaces.find(location);
        if (cached == jsxNamespaces.end()) {
            Symbol* resolvedNamespace = getJsxNamespaceContainerForImplicitImport(location);
            if (!resolvedNamespace || resolvedNamespace == unknownSymbol)
                resolvedNamespace =
                    resolveName(location, getJsxNamespace(location), SymbolFlags::Namespace, nullptr, false);
            Symbol* candidate = nullptr;
            if (resolvedNamespace) {
                Symbol* exported =
                    getSymbol(getExportsOfSymbol(resolveSymbol(resolvedNamespace)), jsx, SymbolFlags::Namespace);
                candidate = exported ? resolveSymbol(exported) : nullptr;
            }
            cached = jsxNamespaces.emplace(location, candidate != unknownSymbol ? candidate : nullptr).first;
        }
        if (cached->second)
            return cached->second;
    }
    Symbol* global = getGlobalSymbol(jsx, SymbolFlags::Namespace, nullptr);
    global = global ? resolveSymbol(global) : nullptr;
    return global != unknownSymbol ? global : nullptr;
}

/// A type of the namespace JSX; errorType when it has none of that name.
Type* Checker::getJsxType(Atom name, const Node* location)
{
    Symbol* jsxNamespace = getJsxNamespaceAt(location);
    Symbol* typeSymbol = jsxNamespace ? getSymbol(getExportsOfSymbol(jsxNamespace), name, SymbolFlags::Type) : nullptr;
    return typeSymbol ? getDeclaredTypeOfSymbol(typeSymbol) : errorType;
}

/// The name of the only property of JSX.ElementAttributesProperty or JSX.ElementChildrenAttribute; "" when the interface is
/// empty, null when it is not there.
Atom Checker::getNameFromJsxElementAttributesContainer(std::string_view container, Symbol* jsxNamespace)
{
    Symbol* symbol = jsxNamespace && jsxNamespace->exports
                         ? getSymbol(jsxNamespace->exports, intern(container), SymbolFlags::Type)
                         : nullptr;
    if (!symbol)
        return nullptr;
    const SymbolVec properties = getPropertiesOfType(getDeclaredTypeOfSymbol(symbol));
    if (properties.empty())
        return intern("");
    if (properties.size() == 1)
        return properties[0]->escapedName;
    if (!symbol->declarations.empty())
        error(symbol->declarations[0], Diagnostics::The_global_type_JSX_0_may_not_have_more_than_one_property,
              {container});
    return nullptr;
}

Atom Checker::getJsxElementChildrenPropertyName(Symbol* jsxNamespace)
{
    // The automatic runtime always passes the children as "children".
    return isJsxAutomaticRuntime(options)
               ? intern("children")
               : getNameFromJsxElementAttributesContainer("ElementChildrenAttribute", jsxNamespace);
}

Type* Checker::getJsxElementTypeAt(const Node* location)
{
    return getJsxType(intern("Element"), location);
}

Type* Checker::getJsxElementClassTypeAt(const Node* location)
{
    Type* type = getJsxType(intern("ElementClass"), location);
    return isErrorType(*this, type) ? nullptr : type;
}

Type* Checker::getJsxStatelessElementTypeAt(const Node* location)
{
    return getUnionType({getJsxElementTypeAt(location), nullType});
}

Type* Checker::getJsxElementTypeTypeAt(Node* location)
{
    const Symbol* jsxNamespace = getJsxNamespaceAt(location);
    Symbol* symbol = jsxNamespace && jsxNamespace->exports
                         ? getSymbol(jsxNamespace->exports, intern("ElementType"), SymbolFlags::Type)
                         : nullptr;
    Type* type = symbol ? instantiateAliasOrInterfaceWithDefaults(symbol, isInJSFile(location), {}) : nullptr;
    return type && !isErrorType(*this, type) ? type : nullptr;
}

Type* Checker::instantiateAliasOrInterfaceWithDefaults(Symbol* managedSym, bool inJs, const TypeVec& typeArguments)
{
    Type* declaredManagedType =
        getDeclaredTypeOfSymbol(managedSym);  // this fills in the type parameters of an alias too
    const auto sizeOf = [](const TypeVec* types) { return types ? types->size() : 0; };
    if (managedSym->flags & SymbolFlags::TypeAlias) {
        const TypeVec* params = getSymbolLinks(managedSym).extra().typeParameters;
        if (sizeOf(params) >= typeArguments.size()) {
            const TypeVec* args = fillMissingTypeArguments(&typeArguments, params, int(typeArguments.size()), inJs);
            return sizeOf(args) == 0 ? declaredManagedType : getTypeAliasInstantiation(managedSym, args);
        }
    }
    if (!(declaredManagedType->objectFlags & ObjectFlags::ClassOrInterface))
        return nullptr;
    InterfaceType* interfaceType = static_cast<InterfaceType*>(declaredManagedType);
    if (sizeOf(interfaceType->typeParameters) < typeArguments.size())
        return nullptr;
    if (!interfaceType->typeParameters)
        return interfaceType;
    return createTypeReference(interfaceType, fillMissingTypeArguments(&typeArguments, interfaceType->typeParameters,
                                                                       int(typeArguments.size()), inJs));
}

// ------------------------------------------------------------------ elements ---

Type* Checker::checkJsxElement(Node* node, std::uint32_t)
{
    checkNodeDeferred(node);
    return getJsxElementTypeAt(node);
}

void Checker::checkJsxElementDeferred(Node* node)
{
    checkJsxOpeningLikeElementOrOpeningFragment(node->expression);
    Node* closing = node->body;
    if (isJsxIntrinsicTagName(closing->name))
        getIntrinsicTagSymbol(closing);
    else
        checkExpression(closing->name);
    checkJsxChildren(node);
}

Type* Checker::checkJsxSelfClosingElement(Node* node, std::uint32_t)
{
    checkNodeDeferred(node);
    return getJsxElementTypeAt(node);
}

void Checker::checkJsxSelfClosingElementDeferred(Node* node)
{
    checkJsxOpeningLikeElementOrOpeningFragment(node);
}

Type* Checker::checkJsxFragment(Node* node)
{
    checkJsxOpeningLikeElementOrOpeningFragment(node->expression);
    // Who names a factory of his own must name the one for fragments too.
    const SourceFile* file = getSourceFileOfNode(node);
    if ((options.jsx == JsxEmit::React || isJsxAutomaticRuntime(options)) &&
        (!options.jsxFactory.empty() || !file->jsxPragma.empty()) && options.jsxFragmentFactory.empty() &&
        file->jsxFragPragma.empty())
        error(
            node,
            !options.jsxFactory.empty()
                ? Diagnostics::
                      The_jsxFragmentFactory_compiler_option_must_be_provided_to_use_JSX_fragments_with_the_jsxFactory_compiler_option
                : Diagnostics::An_jsxFrag_pragma_is_required_when_using_an_jsx_pragma_with_JSX_fragments);
    checkJsxChildren(node);
    Type* jsxElementType = getJsxElementTypeAt(node);
    return isErrorType(*this, jsxElementType) ? anyType : jsxElementType;
}

void Checker::checkJsxPreconditions(Node* errorNode)
{
    if (options.jsx == JsxEmit::None)
        error(errorNode, Diagnostics::Cannot_use_JSX_unless_the_jsx_flag_is_provided);
}

/// The names that the JSX is turned into calls of are used here, though the source does not say them.
void Checker::markJsxAliasReferenced(Node* node)
{
    if (getJsxNamespaceContainerForImplicitImport(node))
        return;
    const Message* factoryError = options.jsx == JsxEmit::React
                                      ? &Diagnostics::This_JSX_tag_requires_0_to_be_in_scope_but_it_could_not_be_found
                                      : nullptr;
    const bool isFragment = node->kind == Kind::JsxOpeningFragment;
    const Node* location = isFragment ? node : node->name;
    const auto mark = [&](Atom name) {
        if (Symbol* symbol = resolveName(location, name, getJsxFactoryMeaning(options), factoryError, true))
            markSymbolReferenced(symbol, SymbolFlags::All);
    };
    // "null" as the factory of fragments says that there is none.
    Atom factoryNamespace = getJsxNamespace(node);
    if (!isFragment || str(factoryNamespace) != "null")
        mark(factoryNamespace);
    // A fragment is an argument of the factory of elements.
    if (isFragment)
        if (const Node* entity = getJsxFactoryEntity(node))
            mark(getFirstIdentifier(entity)->text);
}

void Checker::checkJsxOpeningLikeElementOrOpeningFragment(Node* node)
{
    const bool isOpeningLikeElement = isJsxOpeningLikeElement(node);
    if (isOpeningLikeElement)
        checkGrammarJsxElement(node);
    checkJsxPreconditions(node);
    markJsxAliasReferenced(node);
    Signature* signature = getResolvedSignature(node);
    if (!isOpeningLikeElement)
        return;
    Node* tagName = node->name;
    if (Type* elementTypeConstraint = getJsxElementTypeTypeAt(node)) {
        Type* tagType =
            isJsxIntrinsicTagName(tagName) ? getStringLiteralType(getTextOfJsxName(tagName)) : checkExpression(tagName);
        checkTypeRelatedTo(tagType, elementTypeConstraint, assignableRelation, tagName,
                           &Diagnostics::Its_type_0_is_not_a_valid_JSX_element_type, [&] {
                               return chainDiagnosticMessages(nullptr,
                                                              Diagnostics::_0_cannot_be_used_as_a_JSX_component,
                                                              {getTextOfNode(tagName)});
                           });
    } else {
        checkJsxReturnAssignableToAppropriateBound(getJsxReferenceKind(node), getReturnTypeOfSignature(signature),
                                                   node);
    }
}

int Checker::getJsxReferenceKind(Node* node)
{
    if (isJsxIntrinsicTagName(node->name))
        return ReferenceMixed;
    Type* tagType = getApparentType(checkExpression(node->name));
    if (!getSignaturesOfType(tagType, SignatureKind::Construct).empty())
        return ReferenceComponent;
    return !getSignaturesOfType(tagType, SignatureKind::Call).empty() ? ReferenceFunction : ReferenceMixed;
}

void Checker::checkJsxReturnAssignableToAppropriateBound(int refKind, Type* elemInstanceType, Node* openingLikeElement)
{
    Type* functionConstraint =
        refKind != ReferenceComponent ? getJsxStatelessElementTypeAt(openingLikeElement) : nullptr;
    Type* classConstraint = refKind != ReferenceFunction ? getJsxElementClassTypeAt(openingLikeElement) : nullptr;
    Type* constraint = refKind == ReferenceFunction    ? functionConstraint
                       : refKind == ReferenceComponent ? classConstraint
                       : classConstraint               ? getUnionType({functionConstraint, classConstraint})
                                                       : nullptr;
    if (!constraint)
        return;
    checkTypeRelatedTo(elemInstanceType, constraint, assignableRelation, openingLikeElement->name,
                       refKind == ReferenceFunction    ? &Diagnostics::Its_return_type_0_is_not_a_valid_JSX_element
                       : refKind == ReferenceComponent ? &Diagnostics::Its_instance_type_0_is_not_a_valid_JSX_element
                                                       : &Diagnostics::Its_element_type_0_is_not_a_valid_JSX_element,
                       [&] {
                           return chainDiagnosticMessages(nullptr, Diagnostics::_0_cannot_be_used_as_a_JSX_component,
                                                          {getTextOfNode(openingLikeElement->name)});
                       });
}

Type* Checker::checkJsxExpression(Node* node, std::uint32_t checkMode)
{
    checkGrammarJsxExpression(node);
    if (!node->expression)
        return errorType;
    Type* type = checkExpression(node->expression, checkMode);
    if (node->token && type != anyType && !isArrayType(type))
        error(node, Diagnostics::JSX_spread_child_must_be_an_array_type);
    return type;
}

// ------------------------------------------------------------------ intrinsic elements ---

/// The property of JSX.IntrinsicElements that a tag such as "div" stands for.
Symbol* Checker::getIntrinsicTagSymbol(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (links.resolvedSymbol)
        return links.resolvedSymbol;
    Type* intrinsicElementsType = getJsxType(intern("IntrinsicElements"), node);
    if (isErrorType(*this, intrinsicElementsType)) {
        if (noImplicitAny)
            error(node, Diagnostics::JSX_element_implicitly_has_type_any_because_no_interface_JSX_0_exists,
                  {"IntrinsicElements"});
        return links.resolvedSymbol = unknownSymbol;
    }
    Atom propName = getTextOfJsxName(node->name);
    if (Symbol* intrinsicProp = getPropertyOfType(intrinsicElementsType, propName)) {
        links.writeExtra().jsxFlags |= IntrinsicNamedElement;
        return links.resolvedSymbol = intrinsicProp;
    }
    if (getApplicableIndexInfoForName(intrinsicElementsType, propName)) {
        links.writeExtra().jsxFlags |= IntrinsicIndexedElement;
        return links.resolvedSymbol = intrinsicElementsType->symbol;
    }
    error(node, Diagnostics::Property_0_does_not_exist_on_type_1, {propName, "JSX.IntrinsicElements"});
    return links.resolvedSymbol = unknownSymbol;
}

Type* Checker::getIntrinsicAttributesTypeFromJsxOpeningLikeElement(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (links.extra().resolvedJsxElementAttributesType)
        return links.extra().resolvedJsxElementAttributesType;
    Symbol* symbol = getIntrinsicTagSymbol(node);
    Type* type = errorType;
    if (links.extra().jsxFlags & IntrinsicNamedElement) {
        type = getTypeOfSymbol(symbol);
    } else if (links.extra().jsxFlags & IntrinsicIndexedElement) {
        const IndexInfo* info =
            getApplicableIndexInfoForName(getJsxType(intern("IntrinsicElements"), node), getTextOfJsxName(node->name));
        if (info)
            type = info->type;
    }
    return links.writeExtra().resolvedJsxElementAttributesType = type;
}

/// The attributes for a tag whose type is a string literal: "const Tag = 'div'; <Tag/>". Null when there is no such element.
Type* Checker::getIntrinsicAttributesTypeFromStringLiteralType(Type* type, Node* location)
{
    Type* intrinsicElementsType = getJsxType(intern("IntrinsicElements"), location);
    if (isErrorType(*this, intrinsicElementsType))
        return anyType;
    if (Symbol* intrinsicProp = getPropertyOfType(intrinsicElementsType, static_cast<LiteralType*>(type)->stringValue))
        return getTypeOfSymbol(intrinsicProp);
    return getIndexTypeOfType(intrinsicElementsType, stringType);
}

/// "(props: Attributes) => JSX.Element": an intrinsic element is resolved as a function component.
Signature* Checker::createSignatureForJSXIntrinsic(Node* node, Type* result)
{
    return createCallSignature(nullptr, {createParameter(intern("props"), result)}, getJsxElementTypeAt(node));
}

Type* Checker::createSignatureTypeForJsxIntrinsic(Node* node, Type* result)
{
    return getOrCreateTypeFromSignature(createSignatureForJSXIntrinsic(node, result));
}

// ------------------------------------------------------------------ attributes and children ---

Type* Checker::checkJsxAttributes(Node* node, std::uint32_t checkMode)
{
    return createJsxAttributesTypeFromAttributesProperty(node->parent, checkMode);
}

TypeVec* Checker::checkJsxChildren(Node* node, std::uint32_t checkMode)
{
    TypeVec* childrenTypes = arena.make<TypeVec>();
    for (Node* child : node->list)
        if (isSemanticJsxChild(child))
            childrenTypes->push_back(
                child->kind == Kind::JsxText ? stringType : checkExpressionForMutableDeclaration(child, checkMode));
    return childrenTypes;
}

/// The type of the object that all attributes and the children of an element make.
Type* Checker::createJsxAttributesTypeFromAttributesProperty(Node* openingLikeElement, std::uint32_t checkMode)
{
    SymbolTable allAttributesTable;
    SymbolTable* attributesTable = createSymbolTable();
    Symbol* attributesSymbol = nullptr;
    Node* attributeParent = openingLikeElement;
    Type* spread = emptyJsxObjectType;
    bool hasSpreadAnyType = false;
    Type* typeToIntersect = nullptr;
    bool explicitlySpecifyChildrenAttribute = false;
    std::uint32_t objectFlags = ObjectFlags::JsxAttributes;
    Atom childrenPropertyName = getJsxElementChildrenPropertyName(getJsxNamespaceAt(openingLikeElement));

    const auto createJsxAttributesType = [&]() -> Type* {
        objectFlags |= ObjectFlags::FreshLiteral;
        Type* result = createAnonymousType(attributesSymbol, attributesTable, {}, {}, {});
        result->objectFlags |= objectFlags | ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
        return result;
    };

    if (openingLikeElement->kind != Kind::JsxOpeningFragment) {
        Node* attributes = openingLikeElement->body;
        attributesSymbol = attributes->symbol;
        attributeParent = attributes;
        Type* contextualType = getContextualType(attributes, ContextFlags::None);
        for (Node* attributeDecl : attributes->list) {
            if (attributeDecl->kind == Kind::JsxAttribute) {
                Symbol* member = attributeDecl->symbol;
                Type* exprType = attributeDecl->initializer
                                     ? checkExpressionForMutableDeclaration(attributeDecl->initializer, checkMode)
                                     : trueType;
                objectFlags |= exprType->objectFlags & ObjectFlags::PropagatingFlags;
                Symbol* attributeSymbol = createSymbol(SymbolFlags::Property | member->flags, member->escapedName);
                attributeSymbol->declarations = member->declarations;
                attributeSymbol->parent = member->parent;
                attributeSymbol->valueDeclaration = member->valueDeclaration;
                SymbolLinks& links = getSymbolLinks(attributeSymbol);
                links.type = exprType;
                links.target = member;
                attributesTable->set(attributeSymbol->escapedName, attributeSymbol);
                if (strictNullChecks)
                    allAttributesTable.set(attributeSymbol->escapedName, attributeSymbol);
                if (getTextOfJsxName(attributeDecl->name) == childrenPropertyName)
                    explicitlySpecifyChildrenAttribute = true;
                if (contextualType && (checkMode & CheckMode::Inferential) &&
                    !(checkMode & CheckMode::SkipContextSensitive) && isContextSensitive(attributeDecl))
                    addIntraExpressionInferenceSite(getInferenceContext(attributes),
                                                    attributeDecl->initializer->expression, exprType);
                continue;
            }
            if (!attributesTable->empty()) {
                Type* const before = createJsxAttributesType();  // (it changes `objectFlags`)
                spread = getSpreadType(spread, before, attributesSymbol, objectFlags, false);
                attributesTable = createSymbolTable();
            }
            Type* exprType =
                getReducedType(checkExpression(attributeDecl->expression, checkMode & CheckMode::Inferential));
            if (isTypeAny(exprType))
                hasSpreadAnyType = true;
            if (isValidSpreadType(exprType)) {
                spread = getSpreadType(spread, exprType, attributesSymbol, objectFlags, false);
                if (strictNullChecks)
                    checkSpreadPropOverrides(exprType, allAttributesTable, attributeDecl);
            } else {
                error(attributeDecl->expression, Diagnostics::Spread_types_may_only_be_created_from_object_types);
                typeToIntersect = intersectTypes(*this, typeToIntersect, exprType);
            }
        }
        if (!hasSpreadAnyType && !attributesTable->empty()) {
            Type* const last = createJsxAttributesType();  // (it changes `objectFlags`)
            spread = getSpreadType(spread, last, attributesSymbol, objectFlags, false);
        }
    }

    // What stands between the tags is one more attribute.
    Node* parent = openingLikeElement->parent;
    if ((parent->kind == Kind::JsxElement || parent->kind == Kind::JsxFragment) &&
        parent->expression == openingLikeElement &&
        std::any_of(parent->list.begin(), parent->list.end(), isSemanticJsxChild)) {
        const TypeVec& childrenTypes = *checkJsxChildren(parent, checkMode);
        if (!hasSpreadAnyType && childrenPropertyName && !str(childrenPropertyName).empty()) {
            if (explicitlySpecifyChildrenAttribute)
                error(attributeParent, Diagnostics::_0_are_specified_twice_The_attribute_named_0_will_be_overwritten,
                      {childrenPropertyName});
            Type* contextualType = openingLikeElement->kind == Kind::JsxOpeningElement
                                       ? getApparentTypeOfContextualType(openingLikeElement->body)
                                       : nullptr;
            Type* childrenContextualType =
                contextualType ? getTypeOfPropertyOfContextualType(contextualType, childrenPropertyName) : nullptr;
            Symbol* childrenPropSymbol = createSymbol(SymbolFlags::Property, childrenPropertyName);
            getSymbolLinks(childrenPropSymbol).type =
                childrenTypes.size() == 1 ? childrenTypes[0]
                : childrenContextualType &&
                        someType(childrenContextualType, [this](Type* t) { return isTupleLikeType(*this, t); })
                    ? createTupleType(childrenTypes)
                    : createArrayType(getUnionType(childrenTypes));
            // The declaration says to who reports an error that the property is written in this element.
            Node* declaration = makeNode(*this, Kind::PropertySignature, attributeParent, attributeParent);
            declaration->name = makeNode(*this, Kind::Identifier, attributeParent, declaration);
            declaration->name->text = childrenPropertyName;
            declaration->symbol = childrenPropSymbol;
            childrenPropSymbol->valueDeclaration = declaration;
            SymbolTable* childPropMap = createSymbolTable();
            childPropMap->set(childrenPropertyName, childrenPropSymbol);
            spread = getSpreadType(spread, createAnonymousType(attributesSymbol, childPropMap, {}, {}, {}),
                                   attributesSymbol, objectFlags, false);
        }
    }

    if (hasSpreadAnyType)
        return anyType;
    if (typeToIntersect)
        return spread != emptyJsxObjectType ? getIntersectionType({typeToIntersect, spread}) : typeToIntersect;
    return spread == emptyJsxObjectType ? createJsxAttributesType() : spread;
}

// ------------------------------------------------------------------ which signature an element calls ---

SignatureVec Checker::getUninstantiatedJsxSignaturesOfType(Type* elementType, Node* caller)
{
    if (elementType->flags & TypeFlags::String)
        return {anySignature};
    if (elementType->flags & TypeFlags::StringLiteral) {
        if (Type* intrinsicType = getIntrinsicAttributesTypeFromStringLiteralType(elementType, caller))
            return {createSignatureForJSXIntrinsic(caller, intrinsicType)};
        error(caller, Diagnostics::Property_0_does_not_exist_on_type_1,
              {static_cast<LiteralType*>(elementType)->stringValue, "JSX.IntrinsicElements"});
        return {};
    }
    Type* apparentElemType = getApparentType(elementType);
    // A class goes before a function.
    SignatureVec signatures = getSignaturesOfType(apparentElemType, SignatureKind::Construct);
    if (signatures.empty())
        signatures = getSignaturesOfType(apparentElemType, SignatureKind::Call);
    if (signatures.empty() && (apparentElemType->flags & TypeFlags::Union)) {
        std::vector<SignatureVec> signatureLists;
        for (Type* t : static_cast<UnionType*>(apparentElemType)->types)
            signatureLists.push_back(getUninstantiatedJsxSignaturesOfType(t, caller));
        signatures = getUnionSignatures(signatureLists);
    }
    return signatures;
}

/// The type of React.Fragment, or of what stands for it.
Type* Checker::getJSXFragmentType(Node* node)
{
    const SourceFile* file = getSourceFileOfNode(node);
    const auto cached = jsxFragmentTypes.find(file);
    if (cached != jsxFragmentTypes.end())
        return cached->second;
    Atom factoryName = getJsxNamespace(node);
    if ((options.jsx != JsxEmit::React && options.jsxFragmentFactory.empty()) || str(factoryName) == "null")
        return jsxFragmentTypes[file] = anyType;
    Symbol* factorySymbol = getJsxNamespaceContainerForImplicitImport(node);
    if (!factorySymbol)
        factorySymbol = resolveName(
            node, factoryName, getJsxFactoryMeaning(options),
            &Diagnostics::Using_JSX_fragments_requires_fragment_factory_0_to_be_in_scope_but_it_could_not_be_found,
            true);
    if (!factorySymbol)
        return jsxFragmentTypes[file] = errorType;
    const Atom fragment = intern("Fragment");
    if (factorySymbol->escapedName == fragment)
        return jsxFragmentTypes[file] = getTypeOfSymbol(factorySymbol);
    Symbol* resolvedAlias = factorySymbol->flags & SymbolFlags::Alias ? resolveAlias(factorySymbol) : factorySymbol;
    Symbol* typeSymbol = getSymbol(getExportsOfSymbol(resolvedAlias), fragment, SymbolFlags::BlockScopedVariable);
    return jsxFragmentTypes[file] = typeSymbol ? getTypeOfSymbol(typeSymbol) : errorType;
}

Signature* Checker::resolveJsxOpeningLikeElement(Node* node, SignatureVec* candidatesOutArray, std::uint32_t checkMode)
{
    const bool isFragment = node->kind == Kind::JsxOpeningFragment;
    if (!isFragment && isJsxIntrinsicTagName(node->name)) {
        Type* result = getIntrinsicAttributesTypeFromJsxOpeningLikeElement(node);
        Signature* fakeSignature = createSignatureForJSXIntrinsic(node, result);
        Type* attributesType = checkExpressionWithContextualType(
            node->body, getEffectiveFirstArgForJsxSignature(fakeSignature, node), nullptr, CheckMode::Normal);
        checkTypeAssignableToAndOptionallyElaborate(attributesType, result, node->name, node->body);
        if (!node->typeArguments().empty()) {
            for (Node* typeArgument : node->typeArguments())
                checkSourceElement(typeArgument);
            SourceFile* file = getSourceFileOfNode(node);
            const std::uint32_t start = skipTrivia(file->text, node->typeArguments().pos());
            errorAt(file, start, node->typeArguments().endPos() - start,
                    Diagnostics::Expected_0_type_arguments_but_got_1, {0, node->typeArguments().size()});
        }
        return fakeSignature;
    }
    Type* exprTypes = isFragment ? getJSXFragmentType(node) : checkExpression(node->name);
    Type* apparentType = getApparentType(exprTypes);
    if (isErrorType(*this, apparentType))
        return resolveErrorCall(node);
    const SignatureVec signatures = getUninstantiatedJsxSignaturesOfType(exprTypes, node);
    if (isUntypedFunctionCall(exprTypes, apparentType, signatures.size(), 0))
        return resolveUntypedCall(node);
    if (signatures.empty()) {
        Node* errorNode = isFragment ? node : node->name;
        error(errorNode, Diagnostics::JSX_element_type_0_does_not_have_any_construct_or_call_signatures,
              {getTextOfNode(errorNode)});
        return resolveErrorCall(node);
    }
    return resolveCall(node, signatures, candidatesOutArray, checkMode, SignatureFlags::None);
}

Type* Checker::getEffectiveFirstArgForJsxSignature(Signature* signature, Node* node)
{
    return node->kind == Kind::JsxOpeningFragment || getJsxReferenceKind(node) != ReferenceComponent
               ? getJsxPropsTypeFromCallSignature(signature, node)
               : getJsxPropsTypeFromClassType(signature, node);
}

Type* Checker::getJsxPropsTypeFromCallSignature(Signature* sig, Node* context)
{
    Type* propsType = getJsxManagedAttributesFromLocatedAttributes(context, getJsxNamespaceAt(context),
                                                                   getTypeOfFirstParameterOfSignature(*this, sig));
    Type* intrinsicAttributes = getJsxType(intern("IntrinsicAttributes"), context);
    return isErrorType(*this, intrinsicAttributes) ? propsType : intersectTypes(*this, intrinsicAttributes, propsType);
}

/// The type of the property "props" of the instances a class component makes.
Type* Checker::getJsxPropsTypeOfSignature(Signature* sig, Atom forcedLookupLocation)
{
    if (!sig->compositeSignatures) {
        Type* instanceType = getReturnTypeOfSignature(sig);
        return isTypeAny(instanceType) ? instanceType : getTypeOfPropertyOfType(instanceType, forcedLookupLocation);
    }
    // The props go into the component: for one of several classes they must fit all of them.
    TypeVec results;
    for (Signature* signature : *sig->compositeSignatures) {
        Type* instance = getReturnTypeOfSignature(signature);
        if (isTypeAny(instance))
            return instance;
        Type* propType = getTypeOfPropertyOfType(instance, forcedLookupLocation);
        if (!propType)
            return nullptr;
        results.push_back(propType);
    }
    return getIntersectionType(results);
}

Type* Checker::getStaticTypeOfReferencedJsxConstructor(Node* context)
{
    if (context->kind == Kind::JsxOpeningFragment)
        return getJSXFragmentType(context);
    if (isJsxIntrinsicTagName(context->name))
        return createSignatureTypeForJsxIntrinsic(context,
                                                  getIntrinsicAttributesTypeFromJsxOpeningLikeElement(context));
    Type* tagType = checkExpressionCached(context->name);
    if (tagType->flags & TypeFlags::StringLiteral) {
        Type* result = getIntrinsicAttributesTypeFromStringLiteralType(tagType, context);
        return result ? createSignatureTypeForJsxIntrinsic(context, result) : errorType;
    }
    return tagType;
}

/// JSX.LibraryManagedAttributes<C, P>: what a library makes of the props of a component, for "defaultProps" and the like.
Type* Checker::getJsxManagedAttributesFromLocatedAttributes(Node* context, Symbol* ns, Type* attributesType)
{
    Symbol* managedSym =
        ns && ns->exports ? getSymbol(ns->exports, intern("LibraryManagedAttributes"), SymbolFlags::Type) : nullptr;
    if (!managedSym)
        return attributesType;
    Type* ctorType = getStaticTypeOfReferencedJsxConstructor(context);
    Type* result = instantiateAliasOrInterfaceWithDefaults(managedSym, isInJSFile(context), {ctorType, attributesType});
    return result ? result : attributesType;
}

Type* Checker::getJsxPropsTypeFromClassType(Signature* sig, Node* context)
{
    Symbol* ns = getJsxNamespaceAt(context);
    // Without the interface the props are the first parameter of the constructor; when it is empty, they are the instance.
    Atom forcedLookupLocation = getNameFromJsxElementAttributesContainer("ElementAttributesProperty", ns);
    const bool hasLookupName = forcedLookupLocation && !str(forcedLookupLocation).empty();
    Type* attributesType = hasLookupName          ? getJsxPropsTypeOfSignature(sig, forcedLookupLocation)
                           : forcedLookupLocation ? getReturnTypeOfSignature(sig)
                                                  : getTypeOfFirstParameterOfSignature(*this, sig);
    if (!attributesType) {
        if (hasLookupName && !context->body->list.empty())
            error(context,
                  Diagnostics::JSX_element_class_does_not_support_attributes_because_it_does_not_have_a_0_property,
                  {forcedLookupLocation});
        return unknownType;
    }
    attributesType = getJsxManagedAttributesFromLocatedAttributes(context, ns, attributesType);
    if (isTypeAny(attributesType))
        return attributesType;
    Type* apparentAttributesType = attributesType;
    Type* intrinsicClassAttributes = getJsxType(intern("IntrinsicClassAttributes"), context);
    if (!isErrorType(*this, intrinsicClassAttributes)) {
        // JSX.IntrinsicClassAttributes<T>, for a T that is the instance.
        if (const TypeVec* typeParams =
                getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(intrinsicClassAttributes->symbol)) {
            const TypeVec hostClassType{getReturnTypeOfSignature(sig)};
            const TypeVec* inferredArgs = fillMissingTypeArguments(
                &hostClassType, typeParams, getMinTypeArgumentCount(typeParams), isInJSFile(context));
            intrinsicClassAttributes =
                instantiateType(intrinsicClassAttributes, createTypeMapper(*typeParams, inferredArgs));
        }
        apparentAttributesType = intersectTypes(*this, intrinsicClassAttributes, apparentAttributesType);
    }
    Type* intrinsicAttributes = getJsxType(intern("IntrinsicAttributes"), context);
    return isErrorType(*this, intrinsicAttributes) ? apparentAttributesType
                                                   : intersectTypes(*this, intrinsicAttributes, apparentAttributesType);
}

bool Checker::checkApplicableSignatureForJsxCallLikeElement(
    Node* node, Signature* signature, Relation& relation, std::uint32_t checkMode, bool reportErrors,
    FunctionRef<DiagnosticMessageChain*()> containingMessageChain, ErrorOutputContainer* errorOutput)
{
    const bool isFragment = node->kind == Kind::JsxOpeningFragment;
    Type* paramType = getEffectiveFirstArgForJsxSignature(signature, node);
    Type* attributesType = isFragment ? createJsxAttributesTypeFromAttributesProperty(node, CheckMode::Normal)
                                      : checkExpressionWithContextualType(node->body, paramType, nullptr, checkMode);
    // Attributes that were skipped are missing here, which is no reason to say that there are too many.
    Type* checkAttributesType =
        checkMode & CheckMode::SkipContextSensitive ? getRegularTypeOfObjectLiteral(attributesType) : attributesType;
    return checkTagNameDoesNotExpectTooManyArguments(node, reportErrors, containingMessageChain, errorOutput) &&
           checkTypeRelatedToAndOptionallyElaborate(checkAttributesType, paramType, relation,
                                                    !reportErrors ? nullptr
                                                    : isFragment  ? node
                                                                  : node->name,
                                                    isFragment ? static_cast<Node*>(nullptr) : node->body, nullptr, containingMessageChain,
                                                    errorOutput);
}

/// A factory calls a component with one or two arguments: a function that asks for more cannot be one.
bool Checker::checkTagNameDoesNotExpectTooManyArguments(Node* node, bool reportErrors,
                                                        FunctionRef<DiagnosticMessageChain*()>,
                                                        ErrorOutputContainer* errorOutput)
{
    if (getJsxNamespaceContainerForImplicitImport(node) || node->kind == Kind::JsxOpeningFragment ||
        isJsxIntrinsicTagName(node->name) || node->name->kind == Kind::JsxNamespacedName)
        return true;
    Type* tagType = checkExpression(node->name);
    const SignatureVec tagCallSignatures = getSignaturesOfType(tagType, SignatureKind::Call);
    Node* factory = tagCallSignatures.empty() ? nullptr : getJsxFactoryEntity(node);
    Symbol* factorySymbol = factory ? resolveEntityName(factory, SymbolFlags::Value, true, false, node) : nullptr;
    if (!factorySymbol)
        return true;
    // The most parameters that the first parameter of the factory allows a component to have.
    bool hasFirstParamSignatures = false;
    int maxParamCount = 0;
    for (Signature* sig : getSignaturesOfType(getTypeOfSymbol(factorySymbol), SignatureKind::Call))
        for (Signature* paramSig : getSignaturesOfType(getTypeAtPosition(sig, 0), SignatureKind::Call)) {
            hasFirstParamSignatures = true;
            if (hasEffectiveRestParameter(paramSig))
                return true;
            maxParamCount = std::max(maxParamCount, getParameterCount(paramSig));
        }
    if (!hasFirstParamSignatures)
        return true;
    int absoluteMinArgCount = std::numeric_limits<int>::max();
    for (Signature* tagSig : tagCallSignatures)
        absoluteMinArgCount = std::min(absoluteMinArgCount, getMinArgumentCount(tagSig));
    if (absoluteMinArgCount <= maxParamCount)
        return true;
    if (reportErrors) {
        Node* tagName = node->name;
        const std::string tagText = entityNameToString(tagName);
        Diagnostic diagnostic = createDiagnosticForNode(
            tagName, Diagnostics::Tag_0_expects_at_least_1_arguments_but_the_JSX_factory_2_provides_at_most_3,
            {tagText, absoluteMinArgCount, entityNameToString(factory), maxParamCount});
        const Symbol* tagSymbol = isIdentifier(tagName) ? resolveEntityName(tagName, SymbolFlags::Value, true, true)
                                                        : getNodeLinks(tagName).resolvedSymbol;
        if (tagSymbol && tagSymbol->valueDeclaration)
            addRelatedInfo(&diagnostic, createDiagnosticForNode(tagSymbol->valueDeclaration,
                                                                Diagnostics::_0_is_declared_here, {tagText}));
        reportDiagnostic(std::move(diagnostic), errorOutput);
    }
    return false;
}

TypeVec Checker::inferJsxTypeArguments(Node* node, Signature* signature, std::uint32_t checkMode,
                                       InferenceContext* context)
{
    Type* paramType = getEffectiveFirstArgForJsxSignature(signature, node);
    Type* attributesType = checkExpressionWithContextualType(node->body, paramType, context, checkMode);
    inferTypes(context->inferences, attributesType, paramType);
    return getInferredTypes(context);
}

// ------------------------------------------------------------------ saying which attribute or child is wrong ---

namespace {

/// One child as elaborateElement wants it; "errorNode" is null for a child that does not count.
struct ChildElaboration
{
    Node* errorNode = nullptr;
    Node* innerExpression = nullptr;
    const Message* errorMessage = nullptr;
};

bool isExactOptionalPropertyMismatch(Checker& c, Type* source, Type* target)
{
    return c.maybeTypeOfKind(source, TypeFlags::Undefined) && c.containsMissingType(target);
}

/// TypeScript's elaborateIterableOrArrayLikeTargetElementwise for one child: "nameType" is its number.
bool elaborateChildOfIterable(Checker& c, const ChildElaboration& child, Type* nameType, Type* source, Type* arrayParts,
                              Type* iterationType, Relation& relation,
                              FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
                              ErrorOutputContainer* errorOutput)
{
    Type* targetPropType = iterationType;
    Type* targetIndexedPropType =
        arrayParts != c.neverType ? c.getBestMatchIndexedAccessTypeOrUndefined(source, arrayParts, nameType) : nullptr;
    if (targetIndexedPropType && !(targetIndexedPropType->flags & TypeFlags::IndexedAccess))
        targetPropType = iterationType ? c.getUnionType({iterationType, targetIndexedPropType}) : targetIndexedPropType;
    Type* sourcePropType = targetPropType ? c.getIndexedAccessTypeOrUndefined(source, nameType) : nullptr;
    if (!sourcePropType || c.checkTypeRelatedTo(sourcePropType, targetPropType, relation, nullptr))
        return false;
    if (child.innerExpression && c.elaborateError(child.innerExpression, sourcePropType, targetPropType, relation,
                                                  nullptr, containingMessageChain, errorOutput))
        return true;
    // The expression itself has nothing better to say. Its own type may be more exact than the one in the tuple.
    Type* specificSource = child.innerExpression ? c.checkExpressionForMutableDeclarationWithContextualType(
                                                       child.innerExpression, sourcePropType)
                                                 : sourcePropType;
    if (c.exactOptionalPropertyTypes && isExactOptionalPropertyMismatch(c, specificSource, targetPropType)) {
        c.reportDiagnostic(
            c.createDiagnosticForNode(
                child.errorNode,
                Diagnostics::
                    Type_0_is_not_assignable_to_type_1_with_exactOptionalPropertyTypes_Colon_true_Consider_adding_undefined_to_the_type_of_the_target,
                {c.typeToString(specificSource), c.typeToString(targetPropType)}),
            errorOutput);
        return true;
    }
    const Atom propName = c.getPropertyNameFromType(nameType);
    const auto isOptional = [&](Type* type) {
        const Symbol* prop = c.getPropertyOfType(type, propName);
        return prop && (prop->flags & SymbolFlags::Optional);
    };
    const bool targetIsOptional = isOptional(arrayParts);
    targetPropType = c.removeMissingType(targetPropType, targetIsOptional);
    sourcePropType = c.removeMissingType(sourcePropType, targetIsOptional && isOptional(source));
    const bool related = c.checkTypeRelatedTo(specificSource, targetPropType, relation, child.errorNode,
                                              child.errorMessage, containingMessageChain, errorOutput);
    if (related && specificSource != sourcePropType)
        c.checkTypeRelatedTo(sourcePropType, targetPropType, relation, child.errorNode, child.errorMessage,
                             containingMessageChain, errorOutput);
    return true;
}

}  // namespace

bool Checker::elaborateJsxComponents(Node* node, Type* source, Type* target, Relation& relation,
                                     FunctionRef<DiagnosticMessageChain*()> containingMessageChain,
                                     ErrorOutputContainer* errorOutput)
{
    bool result = false;
    for (Node* prop : node->list) {
        if (prop->kind == Kind::JsxSpreadAttribute)
            continue;
        // "data-x" may be anything.
        Atom name = getTextOfJsxName(prop->name);
        if (str(name).find('-') == std::string_view::npos)
            result = elaborateElement(source, target, relation, prop->name, prop->initializer,
                                      getStringLiteralType(name), nullptr, containingMessageChain, errorOutput) ||
                     result;
    }
    if (node->parent->kind != Kind::JsxOpeningElement || node->parent->parent->kind != Kind::JsxElement)
        return result;

    Node* containingElement = node->parent->parent;
    const PoolVector<Node*> validChildren = getSemanticJsxChildren(containingElement->list);
    if (validChildren.empty())
        return result;
    Atom childPropName = getJsxElementChildrenPropertyName(getJsxNamespaceAt(node));
    if (!childPropName)
        childPropName = intern("children");
    Type* childrenNameType = getStringLiteralType(childPropName);
    Type* childrenTargetType = getIndexedAccessType(target, childrenNameType);
    Node* tagName = node->parent->name;

    // The text of this message has other arguments than the two types that checkTypeRelatedTo fills in: it is made here.
    Message invalidText = Diagnostics::
        _0_components_don_t_accept_text_as_child_elements_Text_in_JSX_has_the_type_string_but_the_expected_type_of_1_is_2;
    const auto getElaborationOfChild = [&](Node* child) {
        ChildElaboration elaboration;
        elaboration.errorNode = child;
        if (child->kind == Kind::JsxText) {
            invalidText.text =
                intern(
                    formatMessage(
                        Diagnostics::
                            _0_components_don_t_accept_text_as_child_elements_Text_in_JSX_has_the_type_string_but_the_expected_type_of_1_is_2,
                        {std::string(getTextOfNode(tagName)), std::string(str(childPropName)),
                         typeToString(childrenTargetType)}))
                    ->text.c_str();
            elaboration.errorMessage = &invalidText;
        } else {
            elaboration.innerExpression = child->kind == Kind::JsxExpression ? child->expression : child;
        }
        return elaboration;
    };
    const auto reportWrongCount = [&](const Message& message) {
        const Diagnostic* diagnostic = error(tagName, message, {childPropName, typeToString(childrenTargetType)});
        if (errorOutput && errorOutput->skipLogging)
            errorOutput->errors.push_back(*diagnostic);
    };

    Type* iterableType = getGlobalIterableType(false);
    Type* anyIterable = iterableType != emptyGenericType
                            ? createTypeFromGenericGlobalType(iterableType, {anyType, voidType, undefinedType})
                            : nullptr;
    const auto isArrayOrTupleLikeType = [this](Type* t) {
        return isArrayLikeType(*this, t) || isTupleLikeType(*this, t);
    };
    const auto takesSeveral = [&](Type* t) {
        return anyIterable ? isTypeAssignableTo(t, anyIterable) : isArrayOrTupleLikeType(t);
    };
    if (validChildren.size() > 1) {
        Type* arrayLikeTargetParts = filterType(childrenTargetType, takesSeveral);
        if (arrayLikeTargetParts != neverType) {
            Type* realSource = createTupleType(*checkJsxChildren(containingElement, CheckMode::Normal));
            Type* arrayParts = filterType(arrayLikeTargetParts, isArrayOrTupleLikeType);
            Type* otherParts = filterType(arrayLikeTargetParts, [&](Type* t) { return !isArrayOrTupleLikeType(t); });
            Type* iterationType =
                otherParts != neverType
                    ? getIterationTypeOfIterable(IterationUse::ForOf, IterationTypeKind::Yield, otherParts, nullptr)
                    : nullptr;
            // TypeScript counts "{}" here, though it is no child: what comes after it is compared with the next one.
            std::size_t index = 0;
            for (Node* child : containingElement->list) {
                if (child->kind == Kind::JsxText && !isSemanticJsxChild(child))
                    continue;
                result = elaborateChildOfIterable(*this, getElaborationOfChild(child),
                                                  getNumberLiteralType(double(index++)), realSource, arrayParts,
                                                  iterationType, relation, containingMessageChain, errorOutput) ||
                         result;
            }
        } else if (!isTypeRelatedTo(getIndexedAccessType(source, childrenNameType), childrenTargetType, relation)) {
            result = true;
            reportWrongCount(
                Diagnostics::
                    This_JSX_tag_s_0_prop_expects_a_single_child_of_type_1_but_multiple_children_were_provided);
        }
        return result;
    }
    if (filterType(childrenTargetType, [&](Type* t) { return !takesSeveral(t); }) != neverType) {
        const ChildElaboration child = getElaborationOfChild(validChildren[0]);
        result = elaborateElement(source, target, relation, child.errorNode, child.innerExpression, childrenNameType,
                                  child.errorMessage, containingMessageChain, errorOutput) ||
                 result;
    } else if (!isTypeRelatedTo(getIndexedAccessType(source, childrenNameType), childrenTargetType, relation)) {
        result = true;
        reportWrongCount(
            Diagnostics::
                This_JSX_tag_s_0_prop_expects_type_1_which_requires_multiple_children_but_only_a_single_child_was_provided);
    }
    return result;
}

// ------------------------------------------------------------------ contextual types ---

Type* Checker::getContextualJsxElementAttributesType(Node* node, std::uint32_t contextFlags)
{
    if (node->kind == Kind::JsxOpeningElement && contextFlags != ContextFlags::IgnoreNodeInferences) {
        // checkExpressionWithContextualType puts the type of the attributes at the element, so that the children find it.
        const int index = findContextualNode(node->parent, contextFlags == 0);
        if (index >= 0)
            return contextualInfos[std::size_t(index)].type;
    }
    return getContextualTypeForArgumentAtIndex(node, 0);
}

Type* Checker::getContextualTypeForChildJsxExpression(Node* node, Node* child, std::uint32_t contextFlags)
{
    Type* attributesType = getApparentTypeOfContextualType(node->expression->body, contextFlags);
    Atom childrenPropertyName = getJsxElementChildrenPropertyName(getJsxNamespaceAt(node));
    if (!attributesType || isTypeAny(attributesType) || !childrenPropertyName || str(childrenPropertyName).empty())
        return nullptr;
    const PoolVector<Node*> realChildren = getSemanticJsxChildren(node->list);
    const std::ptrdiff_t childIndex = std::find(realChildren.begin(), realChildren.end(), child) - realChildren.begin();
    Type* childFieldType = getTypeOfPropertyOfContextualType(attributesType, childrenPropertyName);
    if (!childFieldType || realChildren.size() == 1)
        return childFieldType;
    return mapType(
        childFieldType,
        [&](Type* t) {
            return isArrayLikeType(*this, t) ? getIndexedAccessType(t, getNumberLiteralType(double(childIndex))) : t;
        },
        true);
}

Type* Checker::getContextualTypeForJsxExpression(Node* expr, std::uint32_t contextFlags)
{
    Node* parent = expr->parent;
    if (isJsxAttributeLike(parent))
        return getContextualType(expr, contextFlags);
    return parent->kind == Kind::JsxElement ? getContextualTypeForChildJsxExpression(parent, expr, contextFlags)
                                            : nullptr;
}

Type* Checker::getContextualTypeForJsxAttribute(Node* attribute, std::uint32_t contextFlags)
{
    if (attribute->kind != Kind::JsxAttribute)
        return getContextualType(attribute->parent, contextFlags);
    Type* attributesType = getApparentTypeOfContextualType(attribute->parent, contextFlags);
    if (!attributesType || isTypeAny(attributesType))
        return nullptr;
    return getTypeOfPropertyOfContextualType(attributesType, getTextOfJsxName(attribute->name));
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
