// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The statements of a file: checkSourceFile, checkSourceElement and what it calls for type nodes, type parameters,
// signatures, variables, statements, enums, namespaces, imports and exports, and the check for what is never used.
// Classes, interfaces, overloads, iteration and "await" are in statements2.cpp.
#include "script/internal/tsc/checker.hpp"
#include "script/internal/tsc/scanner.hpp"

#include <algorithm>
#include <cmath>

namespace script {
namespace internal {
namespace tsc {

namespace {

bool isErrorType(Checker& c, Type* type)
{
    return type == c.errorType || ((type->flags & TypeFlags::Any) && type->aliasSymbol);
}

Type* convertAutoToAny(Checker& c, Type* type)
{
    return type == c.autoType ? c.anyType : type == c.autoArrayType ? c.anyArrayType : type;
}

bool isTypeUsableAsPropertyName(Type* type)
{
    return (type->flags & TypeFlags::StringOrNumberLiteralOrUnique) != 0;
}

Type* getLiteralTypeFromPropertyName(Checker& c, Node* name)
{
    if (name->is(Kind::PrivateIdentifier))
        return c.neverType;
    if (name->is(Kind::NumericLiteral))
        return c.getRegularTypeOfLiteralType(c.checkExpression(name));
    if (name->is(Kind::ComputedPropertyName))
        return c.getRegularTypeOfLiteralType(c.checkComputedPropertyName(name));
    if (const Atom propertyName = getPropertyNameForPropertyNameNode(name))
        return c.getStringLiteralType(propertyName);
    if (isExpression(name))
        return c.getRegularTypeOfLiteralType(c.checkExpression(name));
    return c.neverType;
}

bool nameIs(const Node* name, const char* text)
{
    return name && name->is(Kind::Identifier) && str(name->text) == text;
}

bool isIdentifierThatStartsWithUnderscore(const Node* node)
{
    return node && node->is(Kind::Identifier) && !str(node->text).empty() &&
           str(node->text)[0] == '_';
}

FlowNode* fallthroughFlowNodeOf(const Node* clause)
{
    return clause->ext ? clause->ext->fallthroughFlowNode : nullptr;
}

/// The statements of a node that has some, or none.
NodeList statementsOf(const Node* node)
{
    switch (node->kind) {
        case Kind::SourceFile:
        case Kind::Block:
        case Kind::ModuleBlock:
        case Kind::CaseClause:
        case Kind::DefaultClause: return node->list;
        default: return NodeList();
    }
}

bool isInstantiatedModule(const Node* node, bool preserveConstEnums)
{
    const ModuleInstanceState state = getModuleInstanceState(node);
    return state == ModuleInstanceState::Instantiated ||
           (preserveConstEnums && state == ModuleInstanceState::ConstEnumOnly);
}

bool isPotentiallyExecutableNode(const Node* node)
{
    if (node->kind >= Kind::FirstStatement && node->kind <= Kind::LastStatement) {
        if (!node->is(Kind::VariableStatement))
            return true;
        if (getCombinedNodeFlags(node->body) & NodeFlags::BlockScoped)
            return true;
        for (const Node* d : node->body->list)
            if (d->initializer)
                return true;
        return false;
    }
    return node->is(Kind::ClassDeclaration) || node->is(Kind::EnumDeclaration) ||
           node->is(Kind::ModuleDeclaration);
}

const char* moduleKindName(ModuleKind kind)
{
    switch (kind) {
        case ModuleKind::CommonJS: return "CommonJS";
        case ModuleKind::AMD: return "AMD";
        case ModuleKind::UMD: return "UMD";
        case ModuleKind::System: return "System";
        case ModuleKind::ES2015: return "ES2015";
        case ModuleKind::ES2020: return "ES2020";
        case ModuleKind::ES2022: return "ES2022";
        case ModuleKind::ESNext: return "ESNext";
        case ModuleKind::Node16: return "Node16";
        case ModuleKind::Node18: return "Node18";
        case ModuleKind::Node20: return "Node20";
        case ModuleKind::NodeNext: return "NodeNext";
        case ModuleKind::Preserve: return "Preserve";
        default: return "None";
    }
}

/// The node a declaration's scope hangs on: a statement's parent for a variable, the parent for the rest.
Node* getDeclarationContainer(Node* node)
{
    Node* n = getRootDeclaration(node);
    while (n->is(Kind::VariableDeclaration) || n->is(Kind::VariableDeclarationList) ||
           n->is(Kind::ImportSpecifier) || n->is(Kind::NamedImports) ||
           n->is(Kind::NamespaceImport) || n->is(Kind::ImportClause))
        n = n->parent;
    return n->parent;
}

/// The JSDoc comments that belong to a function or a class of a JavaScript file.
PoolVector<Node*> getJSDocTags(const Node* node)
{
    PoolVector<Node*> tags;
    const auto add = [&](const Node* host) {
        if (host->ext && !host->ext->jsDoc.empty())
            for (Node* tag : host->ext->jsDoc.back()->list)
                tags.push_back(tag);
    };
    // The nearest comment only. One before an assignment statement or a parenthesis is not that of the function in it.
    for (const Node* n = node; n && tags.empty(); n = n->parent) {
        add(n);
        const Node* p = n->parent;
        const bool isValueOfParent =
            p && ((p->initializer == n && (p->is(Kind::VariableDeclaration) || p->is(Kind::PropertyAssignment) ||
                                           p->is(Kind::PropertyDeclaration))) ||
                  (p->expression == n && p->is(Kind::ReturnStatement)) ||
                  (n->is(Kind::VariableDeclaration) && p->list.size() && p->list[0] == n) ||
                  (n->is(Kind::VariableDeclarationList) && p->is(Kind::VariableStatement)));
        if (!isValueOfParent)
            break;
    }
    return tags;
}

}  // namespace

// ------------------------------------------------------------------ files ---

void Checker::checkSourceFile(SourceFile* file)
{
    NodeLinks& links = getNodeLinks(file->node);
    if ((links.flags & NodeCheckFlags::TypeChecked) || program.skipTypeChecking(file))
        return;
    checkGrammarSourceFile(file);
    potentialWeakMapSetCollisions.clear();
    potentialReflectCollisions.clear();
    potentialUnusedRenamedBindingElementsInTypes.clear();
    checkSourceElements(file->node->list);
    checkDeferredNodes(file);
    if (isExternalOrCommonJsModule(file)) {
        checkExternalModuleExports(file->node);
        registerForUnusedIdentifiersCheck(file->node);
    }
    if (!file->isDeclarationFile) {
        if (isTrue(options.noUnusedLocals) || isTrue(options.noUnusedParameters))
            checkUnusedIdentifiers(allPotentiallyUnusedIdentifiers[file]);
        checkUnusedRenamedBindingElements();
    }
    for (Node* node : potentialWeakMapSetCollisions)
        checkWeakMapSetCollision(node);
    for (Node* node : potentialReflectCollisions)
        checkReflectCollision(node);
    allPotentiallyUnusedIdentifiers.erase(file);
    links.flags |= NodeCheckFlags::TypeChecked;
}

void Checker::checkSourceElements(NodeList nodes)
{
    for (Node* node : nodes)
        checkSourceElement(node);
}

void Checker::checkSourceElement(Node* node)
{
    if (!node)
        return;
    Node* const saveCurrentNode = currentNode;
    currentNode = node;
    instantiationCount = 0;
    checkSourceElementWorker(node);
    currentNode = saveCurrentNode;
}

/// "@see x" and "{@link x}" in the comments before "node" use the name x.
void Checker::markNamesInJSDoc(const Node* node)
{
    // The comments end where the node starts: go back over them.
    std::string_view before = getSourceFileOfNode(node)->text.substr(0, node->pos);
    for (;;) {
        while (!before.empty() && (isWhiteSpaceSingleLine(static_cast<unsigned char>(before.back())) || before.back() == '\n' || before.back() == '\r'))
            before.remove_suffix(1);
        if (before.size() < 4 || before.substr(before.size() - 2) != "*/") {
            const std::size_t line = before.find_last_of('\n') + 1;  // (0 without one)
            const std::size_t first = before.find_first_not_of(" \t", line);
            if (first == std::string_view::npos || before.substr(first, 2) != "//")
                return;
            before = before.substr(0, first);
            continue;
        }
        const std::size_t open = before.rfind("/*", before.size() - 3);
        if (open == std::string_view::npos)
            return;
        const std::string_view comment = before.substr(open, before.size() - 2 - open);
        before = before.substr(0, open);
        if (comment.substr(0, 3) != "/**")
            continue;
        for (const std::string_view word : {"{@linkcode", "{@linkplain", "{@link", "@see"})
            for (std::size_t at = comment.find(word); at != std::string_view::npos; at = comment.find(word, at)) {
                at += word.size();
                std::size_t from = at;
                while (from < comment.size() && (isWhiteSpaceSingleLine(static_cast<unsigned char>(comment[from])) || comment[from] == '{'))
                    ++from;
                std::size_t to = from;
                for (std::uint32_t size = 0; to < comment.size(); to += size) {
                    const char32_t c = decodeCharacter(comment, std::uint32_t(to), size);
                    if (!(to == from ? isIdentifierStart(c) : isIdentifierPart(c)))
                        break;
                }
                if (from == at || to == from)
                    continue;
                const Atom name = intern(comment.substr(from, to - from));
                // Before a dot a namespace is meant first: not the parameter "a" in "{@link a.A}".
                if (to == comment.size() || comment[to] != '.' || !resolveName(node, name, SymbolFlags::Namespace, nullptr, true))
                    resolveName(node, name, SymbolFlags::Type | SymbolFlags::Namespace | SymbolFlags::Value, nullptr, true);
            }
    }
}

void Checker::checkSourceElementWorker(Node* node)
{
    if ((node->flags & NodeFlags::HasJSDoc) && (isTrue(options.noUnusedLocals) || isTrue(options.noUnusedParameters)))
        markNamesInJSDoc(node);
    const bool saveWithinUnreachableCode = withinUnreachableCode;
    if (options.allowUnreachableCode != Tri::True && !withinUnreachableCode &&
        checkSourceElementUnreachable(node))
        withinUnreachableCode = true;
    switch (node->kind) {
        case Kind::TypeParameter: checkTypeParameter(node); break;
        case Kind::Parameter: checkParameter(node); break;
        case Kind::PropertyDeclaration: checkPropertyDeclaration(node); break;
        case Kind::PropertySignature: checkPropertySignature(node); break;
        case Kind::ConstructorType:
        case Kind::FunctionType:
        case Kind::CallSignature:
        case Kind::ConstructSignature:
        case Kind::IndexSignature: checkSignatureDeclaration(node); break;
        case Kind::MethodDeclaration:
        case Kind::MethodSignature: checkMethodDeclaration(node); break;
        case Kind::ClassStaticBlockDeclaration:
            checkGrammarModifiers(node);
            checkSourceElement(node->body);
            if (node->locals)
                registerForUnusedIdentifiersCheck(node);
            break;
        case Kind::Constructor: checkConstructorDeclaration(node); break;
        case Kind::GetAccessor:
        case Kind::SetAccessor: checkAccessorDeclaration(node); break;
        case Kind::TypeReference: checkTypeReferenceNode(node); break;
        case Kind::TypePredicate: checkTypePredicate(node); break;
        case Kind::TypeQuery: getTypeFromTypeQueryNode(node); break;
        case Kind::TypeLiteral: checkTypeLiteral(node); break;
        case Kind::ArrayType:
        case Kind::ParenthesizedType:
        case Kind::OptionalType:
        case Kind::RestType: checkSourceElement(node->type); break;
        case Kind::TupleType: checkTupleType(node); break;
        case Kind::UnionType:
        case Kind::IntersectionType:
            checkSourceElements(node->list);
            getTypeFromTypeNode(node);
            break;
        case Kind::ThisType: getTypeFromThisTypeNode(node); break;
        case Kind::TypeOperator:
            checkGrammarTypeOperatorNode(node);
            checkSourceElement(node->type);
            break;
        case Kind::ConditionalType:
            checkSourceElement(node->expression);
            checkSourceElement(node->type);
            checkSourceElement(node->initializer);
            checkSourceElement(node->body);
            break;
        case Kind::InferType: checkInferType(node); break;
        case Kind::TemplateLiteralType:
            for (Node* span : node->list) {
                checkSourceElement(span->type);
                checkTypeAssignableTo(getTypeFromTypeNode(span->type), templateConstraintType,
                                      span->type);
            }
            getTypeFromTypeNode(node);
            break;
        case Kind::ImportType:
            checkSourceElement(node->expression);
            if (node->initializer) {
                checkImportAttributeValues(node->initializer);
                checkImportAttributesType(node->initializer);
                getResolutionModeOverride(node->initializer, /*reportErrors*/ true);
            }
            checkTypeReferenceOrImport(node);
            break;
        case Kind::NamedTupleMember: checkNamedTupleMember(node); break;
        case Kind::IndexedAccessType:
            checkSourceElement(node->type);
            checkSourceElement(node->initializer);
            checkIndexedAccessIndexType(getTypeFromIndexedAccessTypeNode(node), node);
            break;
        case Kind::MappedType: checkMappedType(node); break;
        case Kind::JSDocNullableType:
        case Kind::JSDocNonNullableType:
        case Kind::JSDocOptionalType:
        case Kind::JSDocVariadicType:
        case Kind::JSDocAllType:
            checkJSDocTypeIsInJsFile(node);
            checkSourceElement(node->type);
            break;
        case Kind::FunctionDeclaration:
            checkFunctionOrMethodDeclaration(node);
            checkGrammarForGenerator(node);
            checkCollisionsForDeclarationName(node, node->name);
            break;
        case Kind::Block:
        case Kind::ModuleBlock: checkBlock(node); break;
        case Kind::VariableStatement:
            if (!checkGrammarModifiers(node) && !checkGrammarVariableDeclarationList(node->body))
                checkGrammarForDisallowedBlockScopedVariableStatement(node);
            checkVariableDeclarationList(node->body);
            break;
        case Kind::ExpressionStatement:
            checkGrammarStatementInAmbientContext(node);
            checkExpression(node->expression);
            break;
        case Kind::IfStatement: checkIfStatement(node); break;
        case Kind::DoStatement:
            checkGrammarStatementInAmbientContext(node);
            checkSourceElement(node->body);
            checkTruthinessExpression(node->expression);
            break;
        case Kind::WhileStatement:
            checkGrammarStatementInAmbientContext(node);
            checkTruthinessExpression(node->expression);
            checkSourceElement(node->body);
            break;
        case Kind::ForStatement: checkForStatement(node); break;
        case Kind::ForInStatement: checkForInStatement(node); break;
        case Kind::ForOfStatement: checkForOfStatement(node); break;
        case Kind::ContinueStatement:
        case Kind::BreakStatement:
            if (!checkGrammarStatementInAmbientContext(node))
                checkGrammarBreakOrContinueStatement(node);
            break;
        case Kind::ReturnStatement: checkReturnStatement(node); break;
        case Kind::WithStatement: checkWithStatement(node); break;
        case Kind::SwitchStatement: checkSwitchStatement(node); break;
        case Kind::LabeledStatement: checkLabeledStatement(node); break;
        case Kind::ThrowStatement: checkThrowStatement(node); break;
        case Kind::TryStatement: checkTryStatement(node); break;
        case Kind::VariableDeclaration:
            checkGrammarVariableDeclaration(node);
            checkVariableLikeDeclaration(node);
            break;
        case Kind::BindingElement:
            checkGrammarBindingElement(node);
            checkVariableLikeDeclaration(node);
            break;
        case Kind::ClassDeclaration: checkClassDeclaration(node); break;
        case Kind::InterfaceDeclaration: checkInterfaceDeclaration(node); break;
        case Kind::TypeAliasDeclaration: checkTypeAliasDeclaration(node); break;
        case Kind::EnumDeclaration: checkEnumDeclaration(node); break;
        case Kind::EnumMember:
            if (isPrivateIdentifier(node->name))
                error(node, Diagnostics::An_enum_member_cannot_be_named_with_a_private_identifier);
            if (node->initializer)
                checkExpression(node->initializer);
            break;
        case Kind::ModuleDeclaration: checkModuleDeclaration(node); break;
        case Kind::ImportDeclaration: checkImportDeclaration(node); break;
        case Kind::ImportEqualsDeclaration: checkImportEqualsDeclaration(node); break;
        case Kind::ExportDeclaration: checkExportDeclaration(node); break;
        case Kind::ExportAssignment: checkExportAssignment(node); break;
        case Kind::EmptyStatement:
        case Kind::DebuggerStatement: checkGrammarStatementInAmbientContext(node); break;
        case Kind::MissingDeclaration: checkDecorators(node); break;
        default: break;
    }
    withinUnreachableCode = saveWithinUnreachableCode;
}

/// Reports a run of unreachable statements once, from its first one to its last one.
bool Checker::checkSourceElementUnreachable(Node* node)
{
    if (!isPotentiallyExecutableNode(node))
        return false;
    if (reportedUnreachableNodes.count(node))
        return true;
    if (!isSourceElementUnreachable(node))
        return false;
    reportedUnreachableNodes.insert(node);
    const Node* startNode = node;
    const Node* endNode = node;
    const NodeList statements = statementsOf(node->parent);
    const auto at = std::find(statements.begin(), statements.end(), node);
    if (at != statements.end()) {
        for (auto it = at; it != statements.begin();) {
            Node* previous = *--it;
            if (!isPotentiallyExecutableNode(previous) ||
                reportedUnreachableNodes.count(previous) || !isSourceElementUnreachable(previous))
                break;
            startNode = previous;
            reportedUnreachableNodes.insert(previous);
        }
        for (auto it = at + 1; it != statements.end(); ++it) {
            if (!isPotentiallyExecutableNode(*it) || !isSourceElementUnreachable(*it))
                break;
            endNode = *it;
            reportedUnreachableNodes.insert(*it);
        }
    }
    if (options.allowUnreachableCode == Tri::False)
        errorAt(getSourceFileOfNode(node), startNode->pos, endNode->end - startNode->pos,
                Diagnostics::Unreachable_code_detected);
    return true;
}

bool Checker::isSourceElementUnreachable(Node* node)
{
    if (node->flags & NodeFlags::Unreachable) {
        // What is not emitted is not code: a const enum, a namespace of types.
        if (node->is(Kind::EnumDeclaration))
            return !isEnumConst(node) || shouldPreserveConstEnums(options);
        if (node->is(Kind::ModuleDeclaration))
            return isInstantiatedModule(node, shouldPreserveConstEnums(options));
        return true;
    }
    // What the binder cannot know: calls of functions that return "never", switches that are exhaustive.
    return node->flowNode && !isReachableFlowNode(node->flowNode);
}

void Checker::checkNodeDeferred(Node* node)
{
    SourceFile* const file = getSourceFileOfNode(node);
    NodeLinks& links = getNodeLinks(node);
    if (links.deferredNodesQueued || (getNodeLinks(file->node).flags & NodeCheckFlags::TypeChecked))
        return;
    links.deferredNodesQueued = true;
    deferredNodes[file].push_back(node);
}

void Checker::checkDeferredNodes(SourceFile* file)
{
    // Checking one may defer more: the list grows during the loop.
    PoolVector<Node*>& nodes = deferredNodes[file];
    for (std::size_t i = 0; i < nodes.size(); ++i)
        checkDeferredNode(nodes[i]);
    nodes.clear();
}

void Checker::checkDeferredNode(Node* node)
{
    Node* const saveCurrentNode = currentNode;
    currentNode = node;
    instantiationCount = 0;
    switch (node->kind) {
        case Kind::CallExpression:
        case Kind::NewExpression:
        case Kind::TaggedTemplateExpression:
        case Kind::Decorator:
        case Kind::JsxOpeningElement:
            // Deferred when no overload fits: the arguments are to be checked once all the same.
            resolveUntypedCall(node);
            break;
        case Kind::FunctionExpression:
        case Kind::ArrowFunction:
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
            checkFunctionExpressionOrObjectLiteralMethodDeferred(node);
            break;
        case Kind::GetAccessor:
        case Kind::SetAccessor: checkAccessorDeclaration(node); break;
        case Kind::ClassExpression: checkClassExpressionDeferred(node); break;
        case Kind::TypeParameter: checkTypeParameterDeferred(node); break;
        case Kind::JsxSelfClosingElement: checkJsxSelfClosingElementDeferred(node); break;
        case Kind::JsxElement: checkJsxElementDeferred(node); break;
        case Kind::TypeAssertionExpression:
        case Kind::AsExpression:
        case Kind::ParenthesizedExpression: checkAssertionDeferred(node); break;
        case Kind::VoidExpression: checkExpression(node->expression); break;
        case Kind::BinaryExpression:
            if (node->token->is(Kind::InstanceOfKeyword))
                resolveUntypedCall(node);
            break;
        default: break;
    }
    currentNode = saveCurrentNode;
}

// ------------------------------------------------------------------ type parameters and type nodes ---

void Checker::checkTypeParameter(Node* node)
{
    checkGrammarModifiers(node);
    if (node->expression)
        grammarErrorOnFirstToken(node->expression, Diagnostics::Type_expected);
    checkSourceElement(node->type);
    checkSourceElement(node->initializer);
    TypeParameter* const typeParameter =
        getDeclaredTypeOfTypeParameter(getSymbolOfDeclaration(node));
    // Resolved for the errors about circular ones.
    getBaseConstraintOfType(typeParameter);
    if (!hasNonCircularTypeParameterDefault(typeParameter))
        error(node->initializer, Diagnostics::Type_parameter_0_has_a_circular_default,
              {typeToString(typeParameter)});
    Type* const constraintType = getConstraintOfTypeParameter(typeParameter);
    Type* const defaultType = getDefaultFromTypeParameter(typeParameter);
    if (constraintType && defaultType)
        checkTypeAssignableTo(
            defaultType,
            getTypeWithThisArgument(
                instantiateType(constraintType, makeUnaryTypeMapper(typeParameter, defaultType)),
                defaultType),
            node->initializer, &Diagnostics::Type_0_does_not_satisfy_the_constraint_1);
    checkNodeDeferred(node);
    checkTypeNameIsReserved(node->name, Diagnostics::Type_parameter_name_cannot_be_0);
}

void Checker::checkTypeParameterDeferred(Node* node)
{
    Node* const parent = node->parent;
    if (!parent->is(Kind::InterfaceDeclaration) && !isClassLike(parent) &&
        !parent->is(Kind::TypeAliasDeclaration))
        return;
    TypeParameter* const typeParameter =
        getDeclaredTypeOfTypeParameter(getSymbolOfDeclaration(node));
    const std::uint32_t modifiers =
        getTypeParameterModifiers(typeParameter) & (ModifierFlags::In | ModifierFlags::Out);
    if (!modifiers)
        return;
    Symbol* const symbol = getSymbolOfDeclaration(parent);
    if (parent->is(Kind::TypeAliasDeclaration) &&
        !(getDeclaredTypeOfSymbol(symbol)->objectFlags &
          (ObjectFlags::Anonymous | ObjectFlags::Mapped))) {
        error(
            node,
            Diagnostics::
                Variance_annotations_are_only_supported_in_type_aliases_for_object_function_constructor_and_mapped_types);
    } else if (modifiers == ModifierFlags::In || modifiers == ModifierFlags::Out) {
        const bool isOut = modifiers == ModifierFlags::Out;
        Type* const source = createMarkerType(
            symbol, typeParameter, isOut ? markerSubTypeForCheck : markerSuperTypeForCheck);
        Type* const target = createMarkerType(
            symbol, typeParameter, isOut ? markerSuperTypeForCheck : markerSubTypeForCheck);
        Type* const saveVarianceTypeParameter = varianceTypeParameter;
        varianceTypeParameter = typeParameter;
        checkTypeAssignableTo(
            source, target, node,
            &Diagnostics::Type_0_is_not_assignable_to_type_1_as_implied_by_variance_annotation);
        varianceTypeParameter = saveVarianceTypeParameter;
    }
}

void Checker::checkTypeParameters(NodeList typeParameterDeclarations)
{
    bool seenDefault = false;
    for (std::size_t i = 0; i < typeParameterDeclarations.size(); ++i) {
        Node* const node = typeParameterDeclarations[i];
        checkSourceElement(node);
        if (node->initializer) {
            seenDefault = true;
            checkTypeParametersNotReferenced(node->initializer, typeParameterDeclarations, i);
        } else if (seenDefault) {
            error(node,
                  Diagnostics::Required_type_parameters_may_not_follow_optional_type_parameters);
        }
        for (std::size_t j = 0; j < i; ++j)
            if (typeParameterDeclarations[j]->symbol == node->symbol)
                error(node->name, Diagnostics::Duplicate_identifier_0,
                      {declarationNameToString(node->name)});
    }
}

/// A default may name only the type parameters before its own.
void Checker::checkTypeParametersNotReferenced(Node* node, NodeList typeParameters,
                                               std::size_t index)
{
    if (node->is(Kind::TypeReference)) {
        Type* const type = getTypeFromTypeReference(node);
        if (type->flags & TypeFlags::TypeParameter)
            for (std::size_t i = index; i < typeParameters.size(); ++i)
                if (type->symbol == getSymbolOfDeclaration(typeParameters[i]))
                    error(
                        node,
                        Diagnostics::
                            Type_parameter_defaults_can_only_reference_previously_declared_type_parameters);
    }
    forEachChild(node, [&](Node* child) {
        checkTypeParametersNotReferenced(child, typeParameters, index);
        return false;
    });
}

bool Checker::areTypeParametersIdentical(const std::vector<PoolVector<Node*>>& declarations,
                                         const TypeVec* targetParameters)
{
    const std::size_t maxTypeArgumentCount = targetParameters ? targetParameters->size() : 0;
    const std::size_t minTypeArgumentCount = std::size_t(getMinTypeArgumentCount(targetParameters));
    for (const PoolVector<Node*>& sourceParameters : declarations) {
        if (sourceParameters.size() < minTypeArgumentCount ||
            sourceParameters.size() > maxTypeArgumentCount)
            return false;
        for (std::size_t i = 0; i < sourceParameters.size(); ++i) {
            Node* const source = sourceParameters[i];
            Type* const target = (*targetParameters)[i];
            if (source->name->text != target->symbol->escapedName)
                return false;
            Node* const constraint = getEffectiveConstraintOfTypeParameter(source);
            Type* const sourceConstraint = constraint ? getTypeFromTypeNode(constraint) : nullptr;
            Type* const targetConstraint = getConstraintOfTypeParameter(target);
            // A later declaration may leave the constraint out.
            if (sourceConstraint && targetConstraint &&
                !isTypeIdenticalTo(sourceConstraint, targetConstraint))
                return false;
            Type* const sourceDefault =
                source->initializer ? getTypeFromTypeNode(source->initializer) : nullptr;
            Type* const targetDefault = getDefaultFromTypeParameter(target);
            if (sourceDefault && targetDefault && !isTypeIdenticalTo(sourceDefault, targetDefault))
                return false;
        }
    }
    return true;
}

bool Checker::checkTypeNameIsReserved(Node* name, const Message& message)
{
    // The names of the types that are built in cannot be declared.
    static const char* const reserved[] = {"any",    "unknown", "never",    "number",
                                           "bigint", "boolean", "string",   "symbol",
                                           "void",   "object",  "undefined"};
    const std::string_view text =
        name && name->is(Kind::Identifier) ? str(name->text) : std::string_view();
    for (const char* word : reserved)
        if (text == word) {
            error(name, message, {text});
            return true;
        }
    return false;
}

void Checker::checkTypeReferenceNode(Node* node)
{
    const NodeList typeArguments = node->typeArguments();
    checkGrammarTypeArguments(node, typeArguments);
    if (node->is(Kind::TypeReference) && !isInJSFile(node) && typeArguments.present()) {
        // "Foo.<T>" is how JSDoc writes it.
        const std::string_view text = getSourceFileOfNode(node)->text;
        const std::uint32_t pos = skipTrivia(text, node->name->end);
        if (pos < text.size() && text[pos] == '.')
            grammarErrorAtPos(
                node, pos, 1,
                Diagnostics::JSDoc_types_can_only_be_used_inside_documentation_comments);
    }
    checkSourceElements(typeArguments);
    checkTypeReferenceOrImport(node);
}

void Checker::checkTypeReferenceOrImport(Node* node)
{
    Type* const type = getTypeFromTypeNode(node);
    if (isErrorType(*this, type) || !node->typeArguments().present())
        return;
    Symbol* const symbol = getNodeLinks(node).resolvedSymbol;
    if (!symbol)
        return;
    const TypeVec* typeParameters =
        (symbol->flags & SymbolFlags::TypeAlias) ? getSymbolLinks(symbol).extra().typeParameters : nullptr;
    if (!typeParameters && (type->objectFlags & ObjectFlags::Reference))
        typeParameters = getTargetOfReference(type)->localTypeParameters;
    if (typeParameters)
        checkTypeArgumentConstraints(node, *typeParameters);
}

bool Checker::checkTypeArgumentConstraints(Node* node, const TypeVec& typeParameters)
{
    const NodeList nodes = node->typeArguments();
    TypeVec typeArguments;
    TypeMapper* mapper = nullptr;
    bool result = true;
    for (std::size_t i = 0; i < typeParameters.size(); ++i) {
        Type* const constraint = getConstraintOfTypeParameter(typeParameters[i]);
        if (!constraint)
            continue;
        if (!mapper) {
            typeArguments = getEffectiveTypeArguments(node, typeParameters);
            mapper = createTypeMapper(typeParameters, &typeArguments);
        }
        result =
            result && checkTypeAssignableTo(typeArguments[i], instantiateType(constraint, mapper),
                                            i < nodes.size() ? nodes[i] : nullptr,
                                            &Diagnostics::Type_0_does_not_satisfy_the_constraint_1);
    }
    return result;
}

void Checker::checkTypePredicate(Node* node)
{
    Node* parent = node->parent;
    switch (parent->kind) {
        case Kind::ArrowFunction:
        case Kind::CallSignature:
        case Kind::FunctionDeclaration:
        case Kind::FunctionExpression:
        case Kind::FunctionType:
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
            if (parent->type != node)
                parent = nullptr;
            break;
        default: parent = nullptr; break;
    }
    if (!parent) {
        // Not the type a function returns.
        error(
            node,
            Diagnostics::
                A_type_predicate_is_only_allowed_in_return_type_position_for_functions_and_methods);
        return;
    }
    Signature* const signature = getSignatureFromDeclaration(parent);
    TypePredicate* const typePredicate = getTypePredicateOfSignature(signature);
    if (!typePredicate)
        return;
    checkSourceElement(node->type);
    if (typePredicate->kind == TypePredicateKind::This ||
        typePredicate->kind == TypePredicateKind::AssertsThis)
        return;
    if (typePredicate->parameterIndex >= 0) {
        if ((signature->flags & SignatureFlags::HasRestParameter) &&
            std::size_t(typePredicate->parameterIndex) + 1 == signature->parameters.size()) {
            error(node->name, Diagnostics::A_type_predicate_cannot_reference_a_rest_parameter);
        } else if (typePredicate->type) {
            const auto leadingError = [&] {
                return chainDiagnosticMessages(
                    nullptr,
                    Diagnostics::
                        A_type_predicate_s_type_must_be_assignable_to_its_parameter_s_type);
            };
            checkTypeAssignableTo(
                typePredicate->type,
                getTypeOfSymbol(signature->parameters[std::size_t(typePredicate->parameterIndex)]),
                node->type, nullptr, leadingError);
        }
    } else if (node->name) {
        for (Node* parameter : parent->list)
            if (isBindingPattern(parameter->name) &&
                checkIfTypePredicateVariableIsDeclaredInBindingPattern(
                    parameter->name, node->name, typePredicate->parameterName))
                return;
        error(node->name, Diagnostics::Cannot_find_parameter_0, {typePredicate->parameterName});
    }
}

bool Checker::checkIfTypePredicateVariableIsDeclaredInBindingPattern(Node* pattern,
                                                                     Node* predicateVariableNode,
                                                                     Atom predicateVariableName)
{
    for (Node* element : pattern->list) {
        if (element->is(Kind::OmittedExpression))
            continue;
        if (element->name->is(Kind::Identifier) && element->name->text == predicateVariableName) {
            error(predicateVariableNode,
                  Diagnostics::A_type_predicate_cannot_reference_element_0_in_a_binding_pattern,
                  {predicateVariableName});
            return true;
        }
        if (isBindingPattern(element->name) &&
            checkIfTypePredicateVariableIsDeclaredInBindingPattern(
                element->name, predicateVariableNode, predicateVariableName))
            return true;
    }
    return false;
}

void Checker::checkTypeLiteral(Node* node)
{
    checkSourceElements(node->list);
    Type* const type = getTypeFromTypeNode(node);
    checkIndexConstraints(type, type->symbol);
    checkTypeForDuplicateIndexSignatures(node);
    checkObjectTypeForDuplicateDeclarations(node, /*checkPrivateNames*/ false);
}

namespace {

/// The node of T in "T[]", "(T[])" and "[...T[]]", or null.
Node* getArrayElementTypeNode(Node* node)
{
    for (;;) {
        if (node->is(Kind::ParenthesizedType)) {
            node = node->type;
        } else if (node->is(Kind::TupleType) && node->list.size() == 1 &&
                   (node->list[0]->is(Kind::RestType) ||
                    (node->list[0]->is(Kind::NamedTupleMember) && node->list[0]->token))) {
            node = node->list[0]->type;
        } else {
            return node->is(Kind::ArrayType) ? node->type : static_cast<Node*>(nullptr);
        }
    }
}

std::uint32_t getTupleElementFlags(Node* node)
{
    const auto rest = [&] {
        return getArrayElementTypeNode(node->type) ? ElementFlags::Rest : ElementFlags::Variadic;
    };
    switch (node->kind) {
        case Kind::OptionalType: return ElementFlags::Optional;
        case Kind::RestType: return rest();
        case Kind::NamedTupleMember:
            return node->body    ? std::uint32_t(ElementFlags::Optional)
                   : node->token ? rest()
                                 : ElementFlags::Required;
        default: return ElementFlags::Required;
    }
}

}  // namespace

void Checker::checkTupleType(Node* node)
{
    bool seenOptionalElement = false, seenRestElement = false;
    for (Node* e : node->list) {
        std::uint32_t flags = getTupleElementFlags(e);
        if (flags & ElementFlags::Variadic) {
            Type* const type = getTypeFromTypeNode(e->type);
            if (!isArrayType(type) && ((type->flags & TypeFlags::Nullable) ||
                                       !isTypeAssignableTo(type, anyReadonlyArrayType))) {
                error(e, Diagnostics::A_rest_element_type_must_be_an_array_type);
                break;
            }
            if (isArrayType(type) ||
                (isTupleType(type) &&
                 (static_cast<TupleType*>(getTargetOfReference(type))->combinedFlags &
                  ElementFlags::Rest)))
                flags |= ElementFlags::Rest;
        }
        if (flags & ElementFlags::Rest) {
            if (seenRestElement) {
                grammarErrorOnNode(e,
                                   Diagnostics::A_rest_element_cannot_follow_another_rest_element);
                break;
            }
            seenRestElement = true;
        } else if (flags & ElementFlags::Optional) {
            if (seenRestElement) {
                grammarErrorOnNode(e,
                                   Diagnostics::An_optional_element_cannot_follow_a_rest_element);
                break;
            }
            seenOptionalElement = true;
        } else if ((flags & ElementFlags::Required) && seenOptionalElement) {
            grammarErrorOnNode(e,
                               Diagnostics::A_required_element_cannot_follow_an_optional_element);
            break;
        }
    }
    checkSourceElements(node->list);
    getTypeFromTypeNode(node);
}

void Checker::checkNamedTupleMember(Node* node)
{
    if (node->token && node->body)
        grammarErrorOnNode(node, Diagnostics::A_tuple_member_cannot_be_both_optional_and_rest);
    if (node->type->is(Kind::OptionalType))
        grammarErrorOnNode(
            node->type,
            Diagnostics::
                A_labeled_tuple_element_is_declared_as_optional_with_a_question_mark_after_the_name_and_before_the_colon_rather_than_after_the_type);
    if (node->type->is(Kind::RestType))
        grammarErrorOnNode(
            node->type,
            Diagnostics::
                A_labeled_tuple_element_is_declared_as_rest_with_a_before_the_name_rather_than_before_the_type);
    checkSourceElement(node->type);
    getTypeFromTypeNode(node);
}

void Checker::checkMappedType(Node* node)
{
    checkGrammarMappedType(node);
    checkSourceElement(node->name);
    checkSourceElement(node->expression);
    checkSourceElement(node->type);
    if (!node->type)
        reportImplicitAny(node, anyType);
    MappedType* const type = static_cast<MappedType*>(getTypeFromTypeNode(node));
    if (Type* const nameType = getNameTypeFromMappedType(type))
        checkTypeAssignableTo(nameType, stringNumberSymbolType, node->expression);
    else
        checkTypeAssignableTo(getConstraintTypeFromMappedType(type), stringNumberSymbolType,
                              getEffectiveConstraintOfTypeParameter(node->name));
}

void Checker::checkInferType(Node* node)
{
    const Node* n = node;
    while (n && !(n->parent && n->parent->is(Kind::ConditionalType) && n->parent->type == n))
        n = n->parent;
    if (!n)
        grammarErrorOnNode(
            node,
            Diagnostics::
                infer_declarations_are_only_permitted_in_the_extends_clause_of_a_conditional_type);
    checkSourceElement(node->name);
    Symbol* const symbol = getSymbolOfDeclaration(node->name);
    if (symbol->declarations.size() > 1 && typeParametersChecked.insert(symbol).second) {
        const TypeVec typeParameter{getDeclaredTypeOfTypeParameter(symbol)};
        std::vector<PoolVector<Node*>> declarations;
        for (Node* d : symbol->declarations)
            if (d->is(Kind::TypeParameter))
                declarations.push_back({d});
        if (!areTypeParametersIdentical(declarations, &typeParameter)) {
            const std::string name = symbolToString(symbol);
            for (const auto& d : declarations)
                error(d[0]->name,
                      Diagnostics::All_declarations_of_0_must_have_identical_constraints, {name});
        }
    }
    registerForUnusedIdentifiersCheck(node);
}

/// "T?", "?T", "T!" and "!T" are types only in the comments of a JavaScript file.
void Checker::checkJSDocTypeIsInJsFile(Node* node)
{
    if (isInJSFile(node))
        return;
    const bool nullable = node->is(Kind::JSDocNullableType);
    if (!nullable && !node->is(Kind::JSDocNonNullableType)) {
        grammarErrorOnNode(node,
                           Diagnostics::JSDoc_types_can_only_be_used_inside_documentation_comments);
        return;
    }
    const bool postfix = node->type && node->pos == node->type->pos;
    Type* type = node->type ? getTypeFromTypeNode(node->type) : errorType;
    if (nullable && type != neverType && type != voidType)
        type = getUnionType(postfix ? TypeVec{type, undefinedType}
                                    : TypeVec{type, undefinedType, nullType});
    grammarErrorOnNode(
        node,
        postfix
            ? Diagnostics::
                  _0_at_the_end_of_a_type_is_not_valid_TypeScript_syntax_Did_you_mean_to_write_1
            : Diagnostics::
                  _0_at_the_start_of_a_type_is_not_valid_TypeScript_syntax_Did_you_mean_to_write_1,
        {nullable ? "?" : "!", typeToString(type)});
}

/// The format that { "resolution-mode": "import" } asks for, or None.
ModuleFormat Checker::getResolutionModeOverride(Node* attributes, bool reportErrors)
{
    const auto found = std::find_if(attributes->list.begin(), attributes->list.end(), [](const Node* a) {
        return isStringLiteralLike(a->name) && str(a->name->text) == "resolution-mode" && isStringLiteralLike(a->initializer);
    });
    if (found == attributes->list.end())
        return ModuleFormat::None;
    const Node* const attribute = *found;
    const std::string_view value = str(attribute->initializer->text);
    if (value == "import")
        return ModuleFormat::ESM;
    if (value == "require")
        return ModuleFormat::CommonJS;
    if (reportErrors)
        grammarErrorOnNode(attribute->initializer,
                           Diagnostics::resolution_mode_should_be_either_require_or_import);
    return ModuleFormat::None;
}

// ------------------------------------------------------------------ parameters and signatures ---

void Checker::checkParameter(Node* node)
{
    checkGrammarModifiers(node);
    checkVariableLikeDeclaration(node);
    Node* const func = getContainingFunction(node);
    if (hasSyntacticModifier(node, ModifierFlags::ParameterPropertyModifier)) {
        if (isTrue(options.erasableSyntaxOnly))
            error(node, Diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
        if (!(func->is(Kind::Constructor) && nodeIsPresent(func->body)))
            error(
                node,
                Diagnostics::A_parameter_property_is_only_allowed_in_a_constructor_implementation);
        if (func->is(Kind::Constructor) && nameIs(node->name, "constructor"))
            error(node->name, Diagnostics::constructor_cannot_be_used_as_a_parameter_property_name);
    }
    if (!node->initializer && isOptionalDeclaration(node) && isBindingPattern(node->name) &&
        func->body)
        error(node,
              Diagnostics::
                  A_binding_pattern_parameter_cannot_be_optional_in_an_implementation_signature);
    if (nameIs(node->name, "this") || nameIs(node->name, "new")) {
        if (func->list.empty() || func->list[0] != node)
            error(node, Diagnostics::A_0_parameter_must_be_the_first_parameter, {node->name->text});
        if (func->is(Kind::Constructor) || func->is(Kind::ConstructSignature) ||
            func->is(Kind::ConstructorType))
            error(node, Diagnostics::A_constructor_cannot_have_a_this_parameter);
        if (func->is(Kind::ArrowFunction))
            error(node, Diagnostics::An_arrow_function_cannot_have_a_this_parameter);
        if (isAccessor(func))
            error(node, Diagnostics::get_and_set_accessors_cannot_declare_this_parameters);
    }
    // A pattern after "..." is an error of the grammar already.
    if (node->token && !isBindingPattern(node->name) &&
        !isTypeAssignableTo(getReducedType(getTypeOfSymbol(getSymbolOfDeclaration(node))),
                            anyReadonlyArrayType))
        error(node, Diagnostics::A_rest_parameter_must_be_of_an_array_type);
}

void Checker::checkSignatureDeclaration(Node* node)
{
    switch (node->kind) {
        case Kind::IndexSignature: checkGrammarIndexSignature(node); break;
        case Kind::FunctionType:
        case Kind::FunctionDeclaration:
        case Kind::ConstructorType:
        case Kind::CallSignature:
        case Kind::Constructor:
        case Kind::ConstructSignature: checkGrammarFunctionLikeDeclaration(node); break;
        default: break;
    }
    const unsigned bodyFlags = getFunctionFlags(node);
    if ((bodyFlags & FunctionFlags::Async) && !(bodyFlags & FunctionFlags::Invalid)) {
        if ((bodyFlags & FunctionFlags::Generator) && languageVersion < ScriptTarget::ES2018)
            checkExternalEmitHelpers(node, EmitHelpers::Await | EmitHelpers::AsyncGenerator);
        else if (!(bodyFlags & FunctionFlags::Generator) && languageVersion < ScriptTarget::ES2017)
            checkExternalEmitHelpers(node, EmitHelpers::Awaiter);
    }
    checkTypeParameters(getEffectiveTypeParameterDeclarations(node));
    checkUnmatchedJSDocParameters(node);
    for (Node* parameter : node->list)
        checkParameter(parameter);
    if (node->type)
        checkSourceElement(node->type);

    Node* const returnTypeNode = getEffectiveReturnTypeNode(node);
    if (noImplicitAny && !returnTypeNode) {
        if (node->is(Kind::ConstructSignature))
            error(
                node,
                Diagnostics::
                    Construct_signature_which_lacks_return_type_annotation_implicitly_has_an_any_return_type);
        else if (node->is(Kind::CallSignature))
            error(
                node,
                Diagnostics::
                    Call_signature_which_lacks_return_type_annotation_implicitly_has_an_any_return_type);
    }
    if (returnTypeNode) {
        const unsigned functionFlags = getFunctionFlags(node);
        if ((functionFlags & (FunctionFlags::Invalid | FunctionFlags::Generator)) ==
            FunctionFlags::Generator) {
            Type* const returnType = getTypeFromTypeNode(returnTypeNode);
            if (returnType == voidType)
                error(returnTypeNode, Diagnostics::A_generator_cannot_have_a_void_type_annotation);
            else
                checkGeneratorInstantiationAssignabilityToReturnType(returnType, functionFlags,
                                                                     returnTypeNode);
        } else if ((functionFlags & FunctionFlags::AsyncGenerator) == FunctionFlags::Async) {
            checkAsyncFunctionReturnType(node, returnTypeNode);
        }
    }
    if (!node->is(Kind::IndexSignature))
        registerForUnusedIdentifiersCheck(node);
}

/// The names of the "@param" tags of a JavaScript function must be its parameters.
void Checker::checkUnmatchedJSDocParameters(Node* node)
{
    if (!isInJSFile(node))
        return;
    PoolVector<Node*> jsdocParameters;
    for (Node* tag : getJSDocTags(node))
        if (tag->is(Kind::JSDocParameterTag) && tag->name)
            jsdocParameters.push_back(tag);
    if (jsdocParameters.empty())
        return;
    std::unordered_set<Atom> parameters;
    std::unordered_set<std::size_t> excludedParameters;
    for (std::size_t i = 0; i < node->list.size(); ++i) {
        Node* const name = node->list[i]->name;
        if (name->is(Kind::Identifier))
            parameters.insert(name->text);
        else if (isBindingPattern(name))
            excludedParameters.insert(i);
    }
    const auto known = [&](std::size_t index, const Node* name) {
        return excludedParameters.count(index) ||
               (name->is(Kind::Identifier) && (str(name->text).empty() || parameters.count(name->text)));
    };
    if (node->body && containsArgumentsReference(node->body)) {
        const std::size_t last = jsdocParameters.size() - 1;
        const Node* tag = jsdocParameters[last];
        if (tag->name->is(Kind::Identifier) && tag->type && tag->type->type &&
            !known(last, tag->name) && !isArrayType(getTypeFromTypeNode(tag->type->type)))
            error(
                tag->name,
                Diagnostics::
                    JSDoc_param_tag_has_name_0_but_there_is_no_parameter_with_that_name_It_would_match_arguments_if_it_had_an_array_type,
                {tag->name->text});
        return;
    }
    for (std::size_t i = 0; i < jsdocParameters.size(); ++i) {
        const Node* tag = jsdocParameters[i];
        if (known(i, tag->name))
            continue;
        if (tag->name->is(Kind::QualifiedName))
            error(tag->name,
                  Diagnostics::Qualified_name_0_is_not_allowed_without_a_leading_param_object_1,
                  {entityNameToString(tag->name), entityNameToString(tag->name->expression)});
        else if (tag->type && tag->type->pos < tag->name->pos &&  // "@param x text" may be about anything
                 tag->type->type->pos < tag->name->pos)           // and a type made of the tags after it counts as that
            error(tag->name,
                  Diagnostics::JSDoc_param_tag_has_name_0_but_there_is_no_parameter_with_that_name,
                  {tag->name->text});
    }
}

bool Checker::containsArgumentsReference(Node* node)
{
    if (node->is(Kind::Identifier))
        return str(node->text) == "arguments" && isExpressionNode(node) &&
               getResolvedSymbol(node) == argumentsSymbol;
    if (isFunctionLike(node) && !node->is(Kind::ArrowFunction))
        return node->name && node->name->is(Kind::ComputedPropertyName) &&
               containsArgumentsReference(node->name);
    if (isPartOfTypeNode(node))
        return false;
    return forEachChild(node, [this](Node* child) { return containsArgumentsReference(child); });
}

/// "@extends {A<string>}" of a JavaScript class gives the type arguments: it must be the type that "extends" gives.
void Checker::checkJSDocAugmentsTags(Node* classLike, Type* baseType)
{
    const Node* extend = getClassExtendsHeritageElement(classLike);
    if (!extend || !isInJSFile(classLike))
        return;
    const auto rightmostName = [](const Node* expression) -> const Node* {
        return expression->is(Kind::Identifier)                 ? expression
               : expression->is(Kind::PropertyAccessExpression) ? expression->name
                                                                : static_cast<Node*>(nullptr);
    };
    // A class that is no name, such as "mixin(A)", must only fit the comment.
    const bool isName = isEntityNameExpression(extend->expression);
    const std::string_view className = getTextOfNode(isName ? rightmostName(extend->expression) : extend->expression);
    // (Of all the comments before the class, not only of the last one.)
    PoolVector<const Node*> tags;
    if (classLike->ext)
        for (const Node* doc : classLike->ext->jsDoc)
            tags.insert(tags.end(), doc->list.begin(), doc->list.end());
    for (const Node* tag : tags) {
        if (!tag->is(Kind::JSDocAugmentsTag) || !tag->expression)
            continue;
        const Node* name = rightmostName(tag->expression->expression);
        Type* const type = getTypeFromTypeNode(tag->expression);
        if (!name || (isName ? isTypeIdenticalTo(type, baseType) : isTypeAssignableTo(baseType, type)))
            continue;
        // "extends" or "augments", as written.
        std::string_view tagName = getTextOfNode(tag);
        tagName.remove_prefix(std::min(tagName.find_first_not_of('@'), tagName.size()));
        tagName = tagName.substr(0, tagName.find_first_of(" \t\r\n{*"));
        error(name, Diagnostics::JSDoc_0_1_does_not_match_the_extends_2_clause,
              {tagName, name->text, className});
    }
}

/// The return type of an async function must be the global Promise, and what it promises must be possible to await.
void Checker::checkAsyncFunctionReturnType(Node* node, Node* returnTypeNode)
{
    Type* const returnType = getTypeFromTypeNode(returnTypeNode);
    if (isErrorType(*this, returnType))
        return;
    Type* const globalPromiseType = getGlobalPromiseType(/*reportErrors*/ true);
    if (globalPromiseType != emptyGenericType &&
        !((returnType->objectFlags & ObjectFlags::Reference) &&
          getTargetOfReference(returnType) == globalPromiseType)) {
        Type* const awaitedType = getAwaitedTypeNoAlias(returnType);
        error(
            returnTypeNode,
            Diagnostics::
                The_return_type_of_an_async_function_or_method_must_be_the_global_Promise_T_type_Did_you_mean_to_write_Promise_0,
            {typeToString(awaitedType ? awaitedType : voidType)});
        return;
    }
    checkAwaitedType(
        returnType, /*withAlias*/ false, node,
        Diagnostics::
            The_return_type_of_an_async_function_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member);
}

void Checker::checkFunctionOrMethodDeclaration(Node* node)
{
    checkDecorators(node);
    checkSignatureDeclaration(node);
    if (node->name && node->name->is(Kind::ComputedPropertyName))
        checkComputedPropertyName(node->name);
    if (hasBindableName(node)) {
        Symbol* const symbol = getSymbolOfDeclaration(node);
        Symbol* const localSymbol =
            node->ext && node->ext->localSymbol ? node->ext->localSymbol : symbol;
        // A symbol is checked once: at its first declaration of this kind outside JavaScript files.
        for (Node* d : localSymbol->declarations)
            if (d->kind == node->kind && !(d->flags & NodeFlags::JavaScriptFile)) {
                if (d == node)
                    checkFunctionOrConstructorSymbol(localSymbol);
                break;
            }
        // The exported symbol too: the modifiers of all declarations must agree.
        if (symbol->parent)
            checkFunctionOrConstructorSymbol(symbol);
    }
    checkSourceElement(node->body);
    checkAllCodePathsInNonVoidFunctionReturnOrThrow(node, getReturnTypeFromAnnotation(node));
    if (Node* const fullSignature = node->ext ? node->ext->fullSignature : nullptr) {
        checkSourceElement(fullSignature);
        if (!getContextualCallSignature(getTypeFromTypeNode(fullSignature), node))
            error(fullSignature, Diagnostics::A_JSDoc_type_tag_on_a_function_must_have_a_signature_with_the_correct_number_of_arguments);
    }
    if (!getEffectiveReturnTypeNode(node)) {
        const bool isPrivateWithinAmbient = (hasEffectiveModifier(node, ModifierFlags::Private) ||
                                             isPrivateIdentifierClassElementDeclaration(node)) &&
                                            isInAmbientContext(node);
        if (nodeIsMissing(node->body) && !isPrivateWithinAmbient)
            reportImplicitAny(node, anyType);
        // For the errors about what is yielded, which otherwise only a call would report.
        if ((getFunctionFlags(node) & FunctionFlags::Generator) && nodeIsPresent(node->body))
            getReturnTypeOfSignature(getSignatureFromDeclaration(node));
    }
}

// ------------------------------------------------------------------ variables ---

void Checker::checkVariableLikeDeclaration(Node* node)
{
    checkDecorators(node);
    const bool isBinding = node->is(Kind::BindingElement);
    if (!isBinding)
        checkSourceElement(node->type);
    if (!node->name)
        return;
    const bool isTypeSignature =
        isPartOfParameterDeclaration(node) && nodeIsMissing(getContainingFunction(node)->body);
    if (node->name->is(Kind::ComputedPropertyName)) {
        checkComputedPropertyName(node->name);
        if (hasOnlyExpressionInitializer(node) && node->initializer)
            checkExpressionCached(node->initializer);
    }
    if (isBinding) {
        Node* const propertyName = node->expression;
        if (propertyName && node->name->is(Kind::Identifier) && isTypeSignature) {
            // "(({ a: string }) => void)" renames a: checked when the file is done.
            potentialUnusedRenamedBindingElementsInTypes.push_back(node);
            getTypeOfSymbol(getSymbolOfDeclaration(node));  // (for the errors about "any")
            return;
        }
        if (node->parent->is(Kind::ObjectBindingPattern) && node->token && languageVersion < ScriptTarget::ES2018)
            checkExternalEmitHelpers(node, EmitHelpers::Rest);
        if (propertyName && propertyName->is(Kind::ComputedPropertyName))
            checkComputedPropertyName(propertyName);
        Node* const parent = node->parent->parent;
        Type* const parentType = getTypeForBindingElementParent(
            parent, node->token ? CheckMode::RestBindingElement : CheckMode::Normal);
        Node* const name = propertyName ? propertyName : node->name;
        if (parentType && !isBindingPattern(name)) {
            Type* const exprType = getLiteralTypeFromPropertyName(*this, name);
            if (isTypeUsableAsPropertyName(exprType))
                if (Symbol* const property =
                        getPropertyOfType(parentType, getPropertyNameFromType(exprType))) {
                    markPropertyAsReferenced(property, nullptr, /*isSelfTypeAccess*/ false);
                    checkPropertyAccessibility(
                        node, parent->initializer && parent->initializer->is(Kind::SuperKeyword),
                        /*writing*/ false, parentType, property);
                }
        }
    }
    if (isBindingPattern(node->name))
        checkSourceElements(node->name->list);
    if (node->initializer && isTypeSignature) {
        error(
            node,
            Diagnostics::
                A_parameter_initializer_is_only_allowed_in_a_function_or_constructor_implementation);
        return;
    }
    const bool isForInVariable = node->parent->parent->is(Kind::ForInStatement);
    if (isBindingPattern(node->name)) {
        checkBindingPatternDeclaration(node, isForInVariable);
        return;
    }
    Symbol* const symbol = getSymbolOfDeclaration(node);
    if ((symbol->flags & SymbolFlags::Alias) &&
        (isVariableDeclarationInitializedToRequire(node) ||
         (isBinding && isVariableDeclarationInitializedToRequire(node->parent->parent)))) {
        checkAliasSymbol(node);
        return;
    }
    if (node->name->is(Kind::BigIntLiteral))
        error(node->name, Diagnostics::A_bigint_literal_cannot_be_used_as_a_property_name);
    Type* const type = convertAutoToAny(*this, getTypeOfSymbol(symbol));
    if (node == symbol->valueDeclaration) {
        Node* const initializer =
            hasOnlyExpressionInitializer(node) ? getEffectiveInitializer(node) : nullptr;
        // "var ns = {}; ns.x = 1" of a JavaScript file: the type has more than the literal.
        const bool isJSObjectLiteralInitializer =
            initializer && isInJSFile(node) && initializer->is(Kind::ObjectLiteralExpression) &&
            initializer->list.empty() && symbol->exports && !symbol->exports->empty();
        if (initializer && !isJSObjectLiteralInitializer && !isForInVariable) {
            Type* const initializerType = checkExpressionCached(initializer);
            checkTypeAssignableToAndOptionallyElaborate(initializerType, type, node, initializer);
            checkUsingInitializer(node, initializer, initializerType);
        }
        for (Node* d : symbol->declarations)
            if (d != node && isVariableLike(d) && !areDeclarationFlagsIdentical(d, node)) {
                error(node->name, Diagnostics::All_declarations_of_0_must_have_identical_modifiers,
                      {declarationNameToString(node->name)});
                break;
            }
    } else {
        Type* const declarationType =
            convertAutoToAny(*this, getWidenedTypeForVariableLikeDeclaration(node));
        // Here "a?: 1" and "a?: 1 | undefined" say the same, also with exactOptionalPropertyTypes.
        const auto withUndefined = [this](Type* t) {
            Type* const present = removeMissingType(t, /*isOptional*/ true);
            return present == t ? t : getUnionType({present, undefinedType});
        };
        if (!isErrorType(*this, type) && !isErrorType(*this, declarationType) &&
            !isTypeIdenticalTo(withUndefined(type), withUndefined(declarationType)) && !(symbol->flags & SymbolFlags::Assignment))
            errorNextVariableOrPropertyDeclarationMustHaveSameType(symbol->valueDeclaration, type,
                                                                   node, declarationType);
        if (hasOnlyExpressionInitializer(node) && node->initializer)
            checkTypeAssignableToAndOptionallyElaborate(checkExpressionCached(node->initializer),
                                                        declarationType, node, node->initializer);
        if (symbol->valueDeclaration &&
            !areDeclarationFlagsIdentical(node, symbol->valueDeclaration))
            error(node->name, Diagnostics::All_declarations_of_0_must_have_identical_modifiers,
                  {declarationNameToString(node->name)});
    }
    if (!node->is(Kind::PropertyDeclaration) && !node->is(Kind::PropertySignature)) {
        checkExportsOnMergedDeclarations(node);
        if (node->is(Kind::VariableDeclaration) || isBinding)
            checkVarDeclaredNamesNotShadowed(node);
        checkCollisionsForDeclarationName(node, node->name);
    }
}

/// The value that a pattern takes apart: "const { a } = null", "const [] = 1".
void Checker::checkBindingPatternDeclaration(Node* node, bool isForInVariable)
{
    if (isInAmbientContext(node) || findAncestor(node, [](Node* n) {
            return n->is(Kind::InterfaceDeclaration) || n->is(Kind::TypeAliasDeclaration) ||
                   n->is(Kind::TypeLiteral);
        }))
        return;
    const bool needCheckInitializer =
        hasOnlyExpressionInitializer(node) && node->initializer && !isForInVariable;
    bool needCheckWidenedType = true;  // for a pattern without elements
    for (const Node* element : node->name->list)
        needCheckWidenedType = needCheckWidenedType && element->is(Kind::OmittedExpression);
    if (!needCheckInitializer && !needCheckWidenedType)
        return;
    Type* const widenedType = getWidenedTypeForVariableLikeDeclaration(node);
    if (needCheckInitializer) {
        Type* const initializerType = checkExpressionCached(node->initializer);
        if (strictNullChecks && needCheckWidenedType)
            checkNonNullNonVoidType(initializerType, node);
        else
            checkTypeAssignableToAndOptionallyElaborate(initializerType, widenedType, node,
                                                        node->initializer);
    }
    if (needCheckWidenedType) {
        if (node->name->is(Kind::ArrayBindingPattern))
            checkIteratedTypeOrElementType(IterationUse::Destructuring, widenedType, undefinedType,
                                           node);
        else if (strictNullChecks)
            checkNonNullNonVoidType(widenedType, node);
    }
}

/// "using x = value": the value must have a method to dispose of it.
void Checker::checkUsingInitializer(Node* node, Node* initializer, Type* initializerType)
{
    const std::uint32_t blockScopeKind = getCombinedNodeFlags(node) & NodeFlags::BlockScoped;
    const bool isAwaitUsing = blockScopeKind == NodeFlags::AwaitUsing;
    if (!isAwaitUsing && blockScopeKind != NodeFlags::Using)
        return;
    Type* const globalDisposableType = getGlobalDisposableType(/*reportErrors*/ true);
    Type* const globalAsyncDisposableType =
        getGlobalAsyncDisposableType(/*reportErrors*/ isAwaitUsing);
    if (globalDisposableType == emptyObjectType ||
        (isAwaitUsing && globalAsyncDisposableType == emptyObjectType))
        return;
    Type* const type =
        widenTypeForVariableLikeDeclaration(initializerType, node, /*reportErrors*/ false);
    if (isAwaitUsing) {
        checkTypeAssignableTo(
            type,
            getUnionType(
                {globalAsyncDisposableType, globalDisposableType, nullType, undefinedType}),
            initializer,
            &Diagnostics::
                The_initializer_of_an_await_using_declaration_must_be_either_an_object_with_a_Symbol_asyncDispose_or_Symbol_dispose_method_or_be_null_or_undefined);
        return;
    }
    ErrorOutputContainer errorOutput;
    errorOutput.skipLogging = true;
    checkTypeAssignableTo(
        type, getUnionType({globalDisposableType, nullType, undefinedType}), initializer,
        &Diagnostics::
            The_initializer_of_a_using_declaration_must_be_either_an_object_with_a_Symbol_dispose_method_or_be_null_or_undefined,
        nullptr, &errorOutput);
    if (errorOutput.errors.empty())
        return;
    if (globalAsyncDisposableType != emptyObjectType &&
        isTypeAssignableTo(type,
                           getUnionType({globalAsyncDisposableType, nullType, undefinedType})))
        errorOutput.errors.back().next.push_back(*chainDiagnosticMessages(
            nullptr,
            Diagnostics::
                This_initializer_has_a_Symbol_asyncDispose_method_Did_you_mean_to_use_await_using));
    for (Diagnostic& d : errorOutput.errors)
        addDiagnostic(std::move(d));
}

bool Checker::isVariableLike(const Node* node)
{
    switch (node->kind) {
        case Kind::BindingElement:
        case Kind::EnumMember:
        case Kind::Parameter:
        case Kind::PropertyAssignment:
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::ShorthandPropertyAssignment:
        case Kind::VariableDeclaration: return true;
        default: return false;
    }
}

bool Checker::areDeclarationFlagsIdentical(const Node* left, const Node* right)
{
    // A parameter and a variable of one name may differ in "?".
    if ((left->is(Kind::Parameter) && right->is(Kind::VariableDeclaration)) ||
        (left->is(Kind::VariableDeclaration) && right->is(Kind::Parameter)))
        return true;
    if (hasQuestionToken(left) != hasQuestionToken(right))
        return false;
    constexpr std::uint32_t kInteresting = ModifierFlags::Private | ModifierFlags::Protected |
                                           ModifierFlags::Async | ModifierFlags::Abstract |
                                           ModifierFlags::Readonly | ModifierFlags::Static;
    return (getEffectiveModifierFlags(left) & kInteresting) ==
           (getEffectiveModifierFlags(right) & kInteresting);
}

void Checker::errorNextVariableOrPropertyDeclarationMustHaveSameType(Node* firstDeclaration,
                                                                     Type* firstType,
                                                                     Node* nextDeclaration,
                                                                     Type* nextType)
{
    Node* const nextDeclarationName = getNameOfDeclaration(nextDeclaration);
    const bool isProperty = nextDeclaration->is(Kind::PropertyDeclaration) ||
                            nextDeclaration->is(Kind::PropertySignature);
    const std::string declName = declarationNameToString(nextDeclarationName);
    Diagnostic* const err = error(
        nextDeclarationName,
        isProperty
            ? Diagnostics::
                  Subsequent_property_declarations_must_have_the_same_type_Property_0_must_be_of_type_1_but_here_has_type_2
            : Diagnostics::
                  Subsequent_variable_declarations_must_have_the_same_type_Variable_0_must_be_of_type_1_but_here_has_type_2,
        {declName, typeToString(firstType), typeToString(nextType)});
    if (firstDeclaration)
        addRelatedInfo(
            err, createDiagnosticForNode(firstDeclaration, Diagnostics::_0_was_also_declared_here,
                                         {declName}));
}

/// "let x; { var x = 1; }": the "var" is hoisted to where "x" is a "let" already.
void Checker::checkVarDeclaredNamesNotShadowed(Node* node)
{
    if ((getCombinedNodeFlags(node) & NodeFlags::BlockScoped) || isPartOfParameterDeclaration(node))
        return;
    Symbol* const symbol = getSymbolOfDeclaration(node);
    if (!(symbol->flags & SymbolFlags::FunctionScopedVariable) || !node->name->is(Kind::Identifier))
        return;
    Symbol* const local =
        resolveName(node, node->name->text, SymbolFlags::Variable, nullptr, /*isUse*/ false);
    if (!local || local == symbol || !(local->flags & SymbolFlags::BlockScopedVariable) ||
        !local->valueDeclaration ||
        !(getCombinedNodeFlags(local->valueDeclaration) & NodeFlags::BlockScoped))
        return;
    const Node* varDeclList =
        findAncestorKind(local->valueDeclaration, Kind::VariableDeclarationList);
    const Node* container = varDeclList && varDeclList->parent->is(Kind::VariableStatement)
                                ? varDeclList->parent->parent
                                : nullptr;
    // In the scope that the "var" is hoisted to, the binder has reported the two names.
    const bool namesShareScope =
        container && ((container->is(Kind::Block) && isFunctionLike(container->parent)) ||
                      container->is(Kind::ModuleBlock) || container->is(Kind::ModuleDeclaration) ||
                      container->is(Kind::SourceFile));
    if (!namesShareScope) {
        const std::string name = symbolToString(local);
        error(
            node,
            Diagnostics::
                Cannot_initialize_outer_scoped_variable_0_in_the_same_scope_as_block_scoped_declaration_1,
            {name, name});
    }
}

// ------------------------------------------------------------------ merged declarations ---

namespace {
namespace DeclarationSpaces {
enum : unsigned
{
    None = 0,
    ExportValue = 1,
    ExportType = 2,
    ExportNamespace = 4
};
}  // namespace DeclarationSpaces
}  // namespace

unsigned Checker::getDeclarationSpaces(Node* d)
{
    switch (d->kind) {
        case Kind::InterfaceDeclaration:
        case Kind::TypeAliasDeclaration:
        case Kind::MethodSignature:
        case Kind::PropertySignature: return DeclarationSpaces::ExportType;
        case Kind::ModuleDeclaration:
            return isAmbientModule(d) ||
                           getModuleInstanceState(d) != ModuleInstanceState::NonInstantiated
                       ? DeclarationSpaces::ExportNamespace | DeclarationSpaces::ExportValue
                       : DeclarationSpaces::ExportNamespace;
        case Kind::ClassDeclaration:
        case Kind::EnumDeclaration:
        case Kind::EnumMember:
            return DeclarationSpaces::ExportType | DeclarationSpaces::ExportValue;
        case Kind::SourceFile:
            return DeclarationSpaces::ExportType | DeclarationSpaces::ExportValue |
                   DeclarationSpaces::ExportNamespace;
        case Kind::ExportAssignment:
            // "export = a.b" is an alias, any other expression a value.
            if (!isEntityNameExpression(d->expression))
                return DeclarationSpaces::ExportValue;
            [[fallthrough]];
        case Kind::ImportEqualsDeclaration:
        case Kind::NamespaceImport:
        case Kind::ImportClause: {
            unsigned result = DeclarationSpaces::None;
            for (Node* t : resolveAlias(getSymbolOfDeclaration(d))->declarations)
                result |= getDeclarationSpaces(t);
            return result;
        }
        default: return DeclarationSpaces::ExportValue;
    }
}

std::uint32_t Checker::getEffectiveDeclarationFlags(Node* n, std::uint32_t flagsToCheck)
{
    std::uint32_t flags = getCombinedModifierFlags(n);
    // Members of an ambient body are exported and ambient without saying so.
    if (!n->parent->is(Kind::InterfaceDeclaration) && !isClassLike(n->parent) &&
        isInAmbientContext(n)) {
        const Node* container = getEnclosingContainer(n);
        if (container && (container->flags & NodeFlags::ExportContext) &&
            !(flags & ModifierFlags::Ambient) &&
            !(n->parent->is(Kind::ModuleBlock) && isGlobalScopeAugmentation(n->parent->parent)))
            flags |= ModifierFlags::Export;
        flags |= ModifierFlags::Ambient;
    }
    return flags & flagsToCheck;
}

void Checker::checkExportsOnMergedDeclarations(Node* node)
{
    // A local symbol says that the node is exported. Without one, another declaration of the symbol may be.
    Symbol* symbol = node->ext ? node->ext->localSymbol : nullptr;
    if (!symbol) {
        symbol = getSymbolOfDeclaration(node);
        if (!symbol->exportSymbol)
            return;
    }
    if (getDeclarationOfKind(symbol, node->kind) != node)
        return;
    unsigned exported = 0, nonExported = 0, defaultExported = 0;
    for (Node* d : symbol->declarations) {
        const unsigned spaces = getDeclarationSpaces(d);
        const std::uint32_t flags = getEffectiveDeclarationFlags(d, ModifierFlags::ExportDefault);
        (flags & ModifierFlags::Export
             ? (flags & ModifierFlags::Default ? defaultExported : exported)
             : nonExported) |= spaces;
    }
    const unsigned commonExportsAndLocals = exported & nonExported;
    const unsigned commonDefaultAndNonDefault = defaultExported & (exported | nonExported);
    if (!commonExportsAndLocals && !commonDefaultAndNonDefault)
        return;
    for (Node* d : symbol->declarations) {
        const unsigned spaces = getDeclarationSpaces(d);
        Node* const name = getNameOfDeclaration(d);
        if (spaces & commonDefaultAndNonDefault)
            error(
                name,
                Diagnostics::
                    Merged_declaration_0_cannot_include_a_default_export_declaration_Consider_adding_a_separate_export_default_0_declaration_instead,
                {declarationNameToString(name)});
        else if (spaces & commonExportsAndLocals)
            error(
                name,
                Diagnostics::
                    Individual_declarations_in_merged_declaration_0_must_be_all_exported_or_all_local,
                {declarationNameToString(name)});
    }
}

// ------------------------------------------------------------------ names that generated code needs ---

namespace {

bool needCollisionCheckForIdentifier(const Node* node, const Node* identifier, const char* name)
{
    if (!nameIs(identifier, name))
        return false;
    switch (node->kind) {
        case Kind::PropertyDeclaration:
        case Kind::PropertySignature:
        case Kind::MethodDeclaration:
        case Kind::MethodSignature:
        case Kind::GetAccessor:
        case Kind::SetAccessor:
        case Kind::PropertyAssignment: return false;  // always reached through its object
        default: break;
    }
    if (node->flags & NodeFlags::Ambient)
        return false;
    if ((node->is(Kind::ImportClause) || node->is(Kind::ImportEqualsDeclaration) ||
         node->is(Kind::ImportSpecifier)) &&
        isTypeOnlyImportOrExportDeclaration(node))
        return false;
    const Node* root = getRootDeclaration(const_cast<Node*>(node));
    return !(root->is(Kind::Parameter) && nodeIsMissing(root->parent->body));
}

/// True for a "super.x" in a static initializer below "node": it is written with "Reflect" when it is compiled.
bool containsSuperPropertyInStaticInitializer(const Node* node)
{
    if (node->is(Kind::SuperKeyword) &&
        !(node->parent->is(Kind::CallExpression) && node->parent->expression == node)) {
        const Node* container = getSuperContainer(node, /*stopOnFunctions*/ true);
        return container && (container->is(Kind::ClassStaticBlockDeclaration) ||
                             (container->is(Kind::PropertyDeclaration) && isStatic(container)));
    }
    return forEachChild(
        node, [](Node* child) { return containsSuperPropertyInStaticInitializer(child); });
}

}  // namespace

void Checker::checkCollisionsForDeclarationName(Node* node, Node* name)
{
    if (!name)
        return;
    const auto isInstantiated = [&] {
        return !node->is(Kind::ModuleDeclaration) ||
               getModuleInstanceState(node) == ModuleInstanceState::Instantiated;
    };
    if (name->is(Kind::Identifier)) {
        const bool isRequireOrExports = needCollisionCheckForIdentifier(node, name, "require") ||
                                        needCollisionCheckForIdentifier(node, name, "exports");
        const bool isPromise = languageVersion < ScriptTarget::ES2017 &&
                               needCollisionCheckForIdentifier(node, name, "Promise");
        SourceFile* const file = getSourceFileOfNode(node);
        if (!isTrue(options.noEmit) && (isRequireOrExports || isPromise) && isInstantiated() &&
            isExternalOrCommonJsModule(file) &&
            getDeclarationContainer(node)->is(Kind::SourceFile)) {
            const std::string text = declarationNameToString(name);
            if (isRequireOrExports && program.getEmitModuleFormatOfFile(file) < ModuleKind::ES2015)
                error(
                    name,
                    Diagnostics::
                        Duplicate_identifier_0_Compiler_reserves_name_1_in_top_level_scope_of_a_module,
                    {text, text});
            else if (isPromise && (file->node->flags & NodeFlags::HasAsyncFunctions))
                error(
                    name,
                    Diagnostics::
                        Duplicate_identifier_0_Compiler_reserves_name_1_in_top_level_scope_of_a_module_containing_async_functions,
                    {text, text});
        }
        if (languageVersion <= ScriptTarget::ES2021) {
            if (needCollisionCheckForIdentifier(node, name, "WeakMap") ||
                needCollisionCheckForIdentifier(node, name, "WeakSet"))
                potentialWeakMapSetCollisions.push_back(node);
            if (needCollisionCheckForIdentifier(node, name, "Reflect"))
                potentialReflectCollisions.push_back(node);
        }
    }
    if (isClassLike(node)) {
        checkTypeNameIsReserved(name, Diagnostics::Class_name_cannot_be_0);
        if (!isInAmbientContext(node) && nameIs(name, "Object") &&
            program.getEmitModuleFormatOfFile(getSourceFileOfNode(name)) < ModuleKind::ES2015)
            error(
                name,
                Diagnostics::Class_name_cannot_be_Object_when_targeting_ES5_and_above_with_module_0,
                {moduleKindName(moduleKind)});
    } else if (node->is(Kind::EnumDeclaration)) {
        checkTypeNameIsReserved(name, Diagnostics::Enum_name_cannot_be_0);
    }
}

void Checker::checkWeakMapSetCollision(Node* node)
{
    if (!isTrue(options.noEmit) &&
        containsClassWithPrivateIdentifiers.count(getEnclosingBlockScopeContainer(node)))
        error(node,
              Diagnostics::Compiler_reserves_name_0_when_emitting_private_identifier_downlevel,
              {node->name->text});
}

void Checker::checkReflectCollision(Node* node)
{
    if (isTrue(options.noEmit))
        return;
    bool hasCollision = false;
    if (node->is(Kind::ClassExpression)) {
        for (const Node* member : node->list)
            hasCollision = hasCollision || containsSuperPropertyInStaticInitializer(member);
    } else {
        const Node* container =
            node->is(Kind::FunctionExpression) ? node : getEnclosingBlockScopeContainer(node);
        hasCollision = container &&
                       (!container->is(Kind::SourceFile) ||
                        isExternalOrCommonJsModule(getSourceFileOfNode(container))) &&
                       containsSuperPropertyInStaticInitializer(container);
    }
    if (hasCollision)
        error(
            node,
            Diagnostics::
                Duplicate_identifier_0_Compiler_reserves_name_1_when_emitting_super_references_in_static_initializers,
            {declarationNameToString(node->name), "Reflect"});
}

// ------------------------------------------------------------------ statements ---

void Checker::checkBlock(Node* node)
{
    if (node->is(Kind::Block))
        checkGrammarStatementInAmbientContext(node);
    if (isFunctionOrModuleBlock(node)) {
        const bool saveFlowAnalysisDisabled = flowAnalysisDisabled;
        checkSourceElements(node->list);
        flowAnalysisDisabled = saveFlowAnalysisDisabled;
    } else {
        checkSourceElements(node->list);
    }
    if (node->locals)
        registerForUnusedIdentifiersCheck(node);
}

void Checker::checkIfStatement(Node* node)
{
    checkGrammarStatementInAmbientContext(node);
    Type* const type = checkTruthinessExpression(node->expression);
    checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType(node->expression, type, node->body);
    checkSourceElement(node->body);
    if (node->body->is(Kind::EmptyStatement))
        error(node->body, Diagnostics::The_body_of_an_if_statement_cannot_be_the_empty_statement);
    checkSourceElement(node->initializer);
}

void Checker::checkVariableDeclarationList(Node* node)
{
    const std::uint32_t blockScopeKind = getCombinedNodeFlags(node) & NodeFlags::BlockScoped;
    if ((blockScopeKind == NodeFlags::Using || blockScopeKind == NodeFlags::AwaitUsing) &&
        languageVersion < ScriptTarget::ESNext)
        checkExternalEmitHelpers(node, EmitHelpers::AddDisposableResourceAndDisposeResources);
    checkSourceElements(node->list);
}

void Checker::checkForStatement(Node* node)
{
    Node* const initializer = node->initializer;
    const bool isList = initializer && initializer->is(Kind::VariableDeclarationList);
    if (!checkGrammarStatementInAmbientContext(node) && isList)
        checkGrammarVariableDeclarationList(initializer);
    if (isList)
        checkVariableDeclarationList(initializer);
    else if (initializer)
        checkExpression(initializer);
    if (node->expression)
        checkTruthinessExpression(node->expression);
    if (node->type)
        checkExpression(node->type);
    checkSourceElement(node->body);
    if (node->locals)
        registerForUnusedIdentifiersCheck(node);
}

void Checker::checkForOfStatement(Node* node)
{
    checkGrammarForInOrForOfStatement(node);
    if (node->token) {
        const Node* container = getContainingFunctionOrClassStaticBlock(node);
        if (container && container->is(Kind::ClassStaticBlockDeclaration))
            grammarErrorOnNode(
                node->token,
                Diagnostics::for_await_loops_cannot_be_used_inside_a_class_static_block);
        else if (container && languageVersion < ScriptTarget::ES2018 &&
                 (getFunctionFlags(container) & (FunctionFlags::Invalid | FunctionFlags::Async)) == FunctionFlags::Async)
            checkExternalEmitHelpers(node, EmitHelpers::AsyncValues);
    }
    Node* const varExpr = node->initializer;
    if (varExpr->is(Kind::VariableDeclarationList)) {
        checkVariableDeclarationList(varExpr);
    } else {
        Type* const iteratedType = checkRightHandSideOfForOf(node);
        if (varExpr->is(Kind::ArrayLiteralExpression) ||
            varExpr->is(Kind::ObjectLiteralExpression)) {
            checkDestructuringAssignment(varExpr, iteratedType ? iteratedType : errorType,
                                         CheckMode::Normal);
        } else {
            Type* const leftType = checkExpression(varExpr);
            checkReferenceExpression(
                varExpr,
                Diagnostics::
                    The_left_hand_side_of_a_for_of_statement_must_be_a_variable_or_a_property_access,
                Diagnostics::
                    The_left_hand_side_of_a_for_of_statement_may_not_be_an_optional_property_access);
            if (iteratedType)
                checkTypeAssignableToAndOptionallyElaborate(iteratedType, leftType, varExpr,
                                                            node->expression);
        }
    }
    checkSourceElement(node->body);
    if (node->locals)
        registerForUnusedIdentifiersCheck(node);
}

void Checker::checkForInStatement(Node* node)
{
    checkGrammarForInOrForOfStatement(node);
    Type* rightType = checkExpression(node->expression);
    if (hasTypeFacts(rightType, TypeFacts::IsUndefinedOrNull))
        rightType = getNonNullableType(rightType);
    Node* const varExpr = node->initializer;
    if (varExpr->is(Kind::VariableDeclarationList)) {
        if (!varExpr->list.empty() && isBindingPattern(varExpr->list[0]->name))
            error(varExpr->list[0]->name,
                  Diagnostics::
                      The_left_hand_side_of_a_for_in_statement_cannot_be_a_destructuring_pattern);
        checkSourceElements(varExpr->list);
    } else {
        Type* const leftType = checkExpression(varExpr);
        Type* const indexType = getExtractStringType(getIndexType(rightType));
        if (varExpr->is(Kind::ArrayLiteralExpression) || varExpr->is(Kind::ObjectLiteralExpression))
            error(varExpr,
                  Diagnostics::
                      The_left_hand_side_of_a_for_in_statement_cannot_be_a_destructuring_pattern);
        else if (!isTypeAssignableTo((indexType->flags & TypeFlags::Never) ? stringType : indexType,
                                     leftType))
            error(varExpr,
                  Diagnostics::
                      The_left_hand_side_of_a_for_in_statement_must_be_of_type_string_or_any);
        else
            checkReferenceExpression(
                varExpr,
                Diagnostics::
                    The_left_hand_side_of_a_for_in_statement_must_be_a_variable_or_a_property_access,
                Diagnostics::
                    The_left_hand_side_of_a_for_in_statement_may_not_be_an_optional_property_access);
    }
    if (rightType == neverType ||
        !isTypeAssignableToKind(rightType,
                                TypeFlags::NonPrimitive | TypeFlags::InstantiableNonPrimitive))
        error(
            node->expression,
            Diagnostics::
                The_right_hand_side_of_a_for_in_statement_must_be_of_type_any_an_object_type_or_a_type_parameter_but_here_has_type_0,
            {typeToString(rightType)});
    checkSourceElement(node->body);
    if (node->locals)
        registerForUnusedIdentifiersCheck(node);
}

void Checker::checkReturnStatement(Node* node)
{
    // Where no "return" may be, its expression is checked all the same, and always before the return type of the function.
    Type* const exprType = node->expression ? checkExpressionCached(node->expression) : undefinedType;
    if (checkGrammarStatementInAmbientContext(node))
        return;
    Node* const container = getContainingFunctionOrClassStaticBlock(node);
    if (!container || container->is(Kind::ClassStaticBlockDeclaration)) {
        grammarErrorOnFirstToken(
            node, container ? Diagnostics::A_return_statement_cannot_be_used_inside_a_class_static_block
                            : Diagnostics::A_return_statement_can_only_be_used_within_a_function_body);
        return;
    }
    Type* const returnType = getReturnTypeOfSignature(getSignatureFromDeclaration(container));
    if (strictNullChecks || node->expression || (returnType->flags & TypeFlags::Never)) {
        if (container->is(Kind::SetAccessor)) {
            if (node->expression)
                error(node, Diagnostics::Setters_cannot_return_a_value);
        } else if (container->is(Kind::Constructor)) {
            if (node->expression && !checkTypeAssignableToAndOptionallyElaborate(
                                        exprType, returnType, node, node->expression))
                error(
                    node,
                    Diagnostics::
                        Return_type_of_constructor_signature_must_be_assignable_to_the_instance_type_of_the_class);
        } else if (getReturnTypeFromAnnotation(container)) {
            Type* const unwrappedReturnType =
                unwrapReturnType(returnType, getFunctionFlags(container));
            checkReturnExpression(container, unwrappedReturnType ? unwrappedReturnType : returnType,
                                  node, node->expression, exprType);
        }
    } else if (!container->is(Kind::Constructor) && isTrue(options.noImplicitReturns) &&
               !isUnwrappedReturnTypeUndefinedVoidOrAny(container, returnType)) {
        // The function has a return type, but the return statement has no expression.
        error(node, Diagnostics::Not_all_code_paths_return_a_value);
    }
}

/// "node" is the return statement, or the body of an arrow function without braces.
void Checker::checkReturnExpression(Node* container, Type* returnType, Node* node, Node* expr,
                                    Type* exprType, bool inConditionalExpression)
{
    if (expr) {
        const Node* unwrappedExpr = skipParentheses(expr);
        if (unwrappedExpr->is(Kind::ConditionalExpression)) {
            // Each branch on its own, for errors where they are.
            for (Node* branch : std::initializer_list<Node*>{unwrappedExpr->initializer, unwrappedExpr->body})
                checkReturnExpression(container, returnType, node, branch, checkExpression(branch),
                                      /*inConditionalExpression*/ true);
            return;
        }
    }
    const bool isAsync = (getFunctionFlags(container) & FunctionFlags::Async) != 0;
    Type* const unwrappedExprType =
        isAsync
            ? checkAwaitedType(
                  exprType, /*withAlias*/ false, node,
                  Diagnostics::
                      The_return_type_of_an_async_function_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member)
            : exprType;
    Node* const effectiveExpr = expr ? getEffectiveCheckNode(expr) : nullptr;
    Node* const errorNode =
        node->is(Kind::ReturnStatement) && !inConditionalExpression ? node : effectiveExpr;
    checkTypeAssignableToAndOptionallyElaborate(unwrappedExprType, returnType, errorNode, effectiveExpr);
}

void Checker::checkWithStatement(Node* node)
{
    if (!checkGrammarStatementInAmbientContext(node) && (node->flags & NodeFlags::AwaitContext))
        grammarErrorOnFirstToken(
            node, Diagnostics::with_statements_are_not_allowed_in_an_async_function_block);
    checkExpression(node->expression);
    SourceFile* const file = getSourceFileOfNode(node);
    if (hasParseDiagnostics(file))
        return;
    // From "with" to after the ")".
    std::uint32_t end = skipTrivia(file->text, node->expression->end);
    if (end < file->text.size() && file->text[end] == ')')
        ++end;
    grammarErrorAtPos(
        node, node->pos, end - node->pos,
        Diagnostics::
            The_with_statement_is_not_supported_All_symbols_in_a_with_block_will_have_type_any);
}

void Checker::checkSwitchStatement(Node* node)
{
    checkGrammarStatementInAmbientContext(node);
    bool seenDefaultClause = false, hasDuplicateDefaultClause = false;
    Type* const expressionType = checkExpression(node->expression);
    for (Node* clause : node->body->list) {
        if (clause->is(Kind::DefaultClause)) {
            if (seenDefaultClause && !hasDuplicateDefaultClause) {
                grammarErrorOnNode(
                    clause,
                    Diagnostics::
                        A_default_clause_cannot_appear_more_than_once_in_a_switch_statement);
                hasDuplicateDefaultClause = true;
            }
            seenDefaultClause = true;
        } else {
            Type* const caseType = checkExpression(clause->expression);
            if (!(caseType->flags & TypeFlags::Nullable) &&
                !isTypeComparableTo(expressionType, caseType))
                // Not comparable that way: say what is wrong the other way round.
                checkTypeComparableTo(caseType, expressionType, clause->expression);
        }
        checkSourceElements(clause->list);
        FlowNode* const fallthrough = fallthroughFlowNodeOf(clause);
        if (isTrue(options.noFallthroughCasesInSwitch) && fallthrough &&
            isReachableFlowNode(fallthrough))
            error(clause, Diagnostics::Fallthrough_case_in_switch);
    }
    if (node->body->locals)
        registerForUnusedIdentifiersCheck(node->body);
}

void Checker::checkLabeledStatement(Node* node)
{
    Node* const label = node->name;
    if (!checkGrammarStatementInAmbientContext(node)) {
        for (const Node* n = node->parent; n && !isFunctionLike(n); n = n->parent)
            if (n->is(Kind::LabeledStatement) && n->name->text == label->text) {
                grammarErrorOnNode(label, Diagnostics::Duplicate_label_0, {getTextOfNode(label)});
                break;
            }
    }
    // The binder marks a label that no "break" and no "continue" names.
    if ((label->flags & NodeFlags::Unreachable) && options.allowUnusedLabels == Tri::False)
        error(label, Diagnostics::Unused_label);
    checkSourceElement(node->body);
}

void Checker::checkThrowStatement(Node* node)
{
    if (!checkGrammarStatementInAmbientContext(node) && node->expression &&
        node->expression->is(Kind::Identifier) && str(node->expression->text).empty()) {
        SourceFile* const file = getSourceFileOfNode(node);
        std::uint32_t start = 0, length = 0;
        getSpanOfTokenAtPosition(file, node->pos, start, length);
        grammarErrorAtPos(node, start + length, 0, Diagnostics::Line_break_not_permitted_here);
    }
    if (node->expression)
        checkExpression(node->expression);
}

void Checker::checkTryStatement(Node* node)
{
    checkGrammarStatementInAmbientContext(node);
    checkBlock(node->body);
    if (Node* const catchClause = node->initializer) {
        if (Node* const declaration = catchClause->name) {
            checkVariableLikeDeclaration(declaration);
            if (Node* const typeNode = getEffectiveTypeAnnotationNode(declaration)) {
                if (!(getTypeFromTypeNode(typeNode)->flags & TypeFlags::AnyOrUnknown))
                    grammarErrorOnFirstToken(
                        typeNode,
                        Diagnostics::
                            Catch_clause_variable_type_annotation_must_be_any_or_unknown_if_specified);
            } else if (declaration->initializer) {
                grammarErrorOnFirstToken(
                    declaration->initializer,
                    Diagnostics::Catch_clause_variable_cannot_have_an_initializer);
            } else if (catchClause->body->locals && catchClause->locals) {
                for (const auto& caught : *catchClause->locals) {
                    const Symbol* blockLocal = catchClause->body->locals->get(caught.first);
                    if (blockLocal && blockLocal->valueDeclaration &&
                        (blockLocal->flags & SymbolFlags::BlockScopedVariable))
                        grammarErrorOnNode(
                            blockLocal->valueDeclaration,
                            Diagnostics::Cannot_redeclare_identifier_0_in_catch_clause,
                            {caught.first});
                }
            }
        }
        checkBlock(catchClause->body);
    }
    if (node->expression)
        checkBlock(node->expression);
}

// ------------------------------------------------------------------ type aliases and enums ---

/// An interface, a type or a class right after "if (x)" is an error of its own.
bool Checker::allowsBlockDeclarations(const Node* parent)
{
    switch (parent->kind) {
        case Kind::IfStatement:
        case Kind::DoStatement:
        case Kind::WhileStatement:
        case Kind::WithStatement:
        case Kind::ForStatement:
        case Kind::ForInStatement:
        case Kind::ForOfStatement: return false;
        case Kind::LabeledStatement: return allowsBlockDeclarations(parent->parent);
        default: return true;
    }
}

void Checker::checkTypeAliasDeclaration(Node* node)
{
    checkGrammarModifiers(node);
    checkTypeNameIsReserved(node->name, Diagnostics::Type_alias_name_cannot_be_0);
    if (!allowsBlockDeclarations(node->parent))
        grammarErrorOnNode(node, Diagnostics::_0_declarations_can_only_be_declared_inside_a_block,
                           {"type"});
    checkExportsOnMergedDeclarations(node);
    checkTypeParameters(node->typeParameters);
    if (node->type->is(Kind::IntrinsicKeyword)) {
        static const char* const intrinsicTypes[] = {"Uppercase", "Lowercase", "Capitalize",
                                                     "Uncapitalize", "NoInfer"};
        const std::string_view name = str(node->name->text);
        const std::size_t count = node->typeParameters.size();
        const bool isKnown = count == 0 ? name == "BuiltinIteratorReturn"
                                        : count == 1 && std::find(std::begin(intrinsicTypes),
                                                                  std::end(intrinsicTypes),
                                                                  name) != std::end(intrinsicTypes);
        if (!isKnown)
            error(
                node->type,
                Diagnostics::
                    The_intrinsic_keyword_can_only_be_used_to_declare_compiler_provided_intrinsic_types);
        return;
    }
    checkSourceElement(node->type);
    registerForUnusedIdentifiersCheck(node);
}

void Checker::computeEnumMemberValues(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (links.flags & NodeCheckFlags::EnumValuesComputed)
        return;
    links.flags |= NodeCheckFlags::EnumValuesComputed;
    EvaluatorResult autoValue;
    autoValue.kind = EvaluatorResult::Kind::Number;
    Node* previous = nullptr;
    for (Node* member : node->list) {
        const EvaluatorResult result = computeEnumMemberValue(member, autoValue, previous);
        getNodeLinks(member).writeExtra().enumMemberValue = result;
        autoValue = EvaluatorResult();
        if (result.kind == EvaluatorResult::Kind::Number) {
            autoValue.kind = EvaluatorResult::Kind::Number;
            autoValue.number = result.number + 1;
        }
        previous = member;
    }
}

EvaluatorResult Checker::computeEnumMemberValue(Node* member, const EvaluatorResult& autoValue,
                                                Node* previous)
{
    if (isComputedNonLiteralName(member->name)) {
        error(member->name, Diagnostics::Computed_property_names_are_not_allowed_in_enums);
        checkExpressionCached(member->name->expression);
    } else if (member->name->is(Kind::BigIntLiteral)) {
        error(member->name, Diagnostics::An_enum_member_cannot_have_a_numeric_name);
    } else {
        const std::string_view text = str(getTextOfPropertyName(member->name));
        if (isNumericLiteralName(text) && text != "Infinity" && text != "-Infinity" &&
            text != "NaN")
            error(member->name, Diagnostics::An_enum_member_cannot_have_a_numeric_name);
    }
    if (member->initializer)
        return computeConstantEnumMemberValue(member);
    // A member of an ambient enum that is not const has a value nobody knows.
    if (isInAmbientContext(member->parent) && !isEnumConst(member->parent))
        return EvaluatorResult();
    if (autoValue.kind == EvaluatorResult::Kind::None) {
        error(member->name, Diagnostics::Enum_member_must_have_initializer);
        return EvaluatorResult();
    }
    if (getIsolatedModules(options) && previous && previous->initializer) {
        const EvaluatorResult prevValue = getEnumMemberValue(previous);
        if (prevValue.kind != EvaluatorResult::Kind::Number || prevValue.resolvedOtherFiles)
            error(
                member->name,
                Diagnostics::
                    Enum_member_following_a_non_literal_numeric_member_must_have_an_initializer_when_isolatedModules_is_enabled);
    }
    return autoValue;
}

EvaluatorResult Checker::computeConstantEnumMemberValue(Node* member)
{
    const bool isConstEnum = isEnumConst(member->parent);
    Node* const initializer = member->initializer;
    const EvaluatorResult result = evaluate(initializer, member);
    if (result.kind != EvaluatorResult::Kind::None) {
        if (isConstEnum && result.kind == EvaluatorResult::Kind::Number &&
            !std::isfinite(result.number))
            error(initializer,
                  std::isnan(result.number)
                      ? Diagnostics::
                            const_enum_member_initializer_was_evaluated_to_disallowed_value_NaN
                      : Diagnostics::
                            const_enum_member_initializer_was_evaluated_to_a_non_finite_value);
        else if (getIsolatedModules(options) && result.kind == EvaluatorResult::Kind::String &&
                 !result.isSyntacticallyString)
            error(
                initializer,
                Diagnostics::
                    _0_has_a_string_type_but_must_have_syntactically_recognizable_string_syntax_when_isolatedModules_is_enabled,
                {std::string(str(member->parent->name->text)) + "." +
                 std::string(str(getTextOfPropertyName(member->name)))});
    } else if (isConstEnum) {
        error(initializer,
              Diagnostics::const_enum_member_initializers_must_be_constant_expressions);
    } else if (isInAmbientContext(member->parent)) {
        error(initializer,
              Diagnostics::
                  In_ambient_enum_declarations_member_initializer_must_be_constant_expression);
    } else {
        checkTypeAssignableTo(
            checkExpression(initializer), numberType, initializer,
            &Diagnostics::
                Type_0_is_not_assignable_to_type_1_as_required_for_computed_enum_member_values);
    }
    return result;
}

EvaluatorResult Checker::getEnumMemberValue(Node* member)
{
    computeEnumMemberValues(member->parent);
    return getNodeLinks(member).extra().enumMemberValue;
}

void Checker::checkEnumDeclaration(Node* node)
{
    checkGrammarModifiers(node);
    checkCollisionsForDeclarationName(node, node->name);
    checkExportsOnMergedDeclarations(node);
    checkSourceElements(node->list);
    if (isTrue(options.erasableSyntaxOnly) && !isInAmbientContext(node))
        error(node, Diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
    computeEnumMemberValues(node);

    // The symbol inside the module has also the declarations of this module block that are not exported.
    if (node->ext && node->ext->localSymbol)
        checkEnumDeclarationsAgree(node, node->ext->localSymbol);
    checkEnumDeclarationsAgree(node, getSymbolOfDeclaration(node));
}

/// What the declarations of one enum must agree on is checked once, at the first one.
void Checker::checkEnumDeclarationsAgree(Node* node, Symbol* enumSymbol)
{
    if (getDeclarationOfKind(enumSymbol, node->kind) != node)
        return;
    const bool enumIsConst = isEnumConst(node);
    bool seenEnumMissingInitialInitializer = false;
    for (Node* d : enumSymbol->declarations) {
        if (!d->is(Kind::EnumDeclaration))
            continue;
        if (isEnumConst(d) != enumIsConst)
            error(d->name, Diagnostics::Enum_declarations_must_all_be_const_or_non_const);
        if (d->list.empty() || d->list[0]->initializer)
            continue;
        if (seenEnumMissingInitialInitializer)
            error(
                d->list[0]->name,
                Diagnostics::
                    In_an_enum_with_multiple_declarations_only_one_declaration_can_omit_an_initializer_for_its_first_enum_element);
        seenEnumMissingInitialInitializer = true;
    }
}

// ------------------------------------------------------------------ namespaces ---

void Checker::checkModuleDeclaration(Node* node)
{
    if (node->body) {
        checkSourceElement(node->body);
        if (!isGlobalScopeAugmentation(node))
            registerForUnusedIdentifiersCheck(node);
    }
    const bool isGlobalAugmentation = isGlobalScopeAugmentation(node);
    const bool inAmbientContext = isInAmbientContext(node);
    if (isGlobalAugmentation && !inAmbientContext)
        error(
            node->name,
            Diagnostics::
                Augmentations_for_the_global_scope_should_have_declare_modifier_unless_they_appear_in_already_ambient_context);
    const bool isAmbientExternalModule = isAmbientModule(node);
    if (checkGrammarModuleElementContext(
            node,
            isAmbientExternalModule
                ? Diagnostics::
                      An_ambient_module_declaration_is_only_allowed_at_the_top_level_in_a_file
                : Diagnostics::
                      A_namespace_declaration_is_only_allowed_at_the_top_level_of_a_namespace_or_module))
        return;  // in a wrong place: nothing more, which would only follow from it
    if (!checkGrammarModifiers(node) && !inAmbientContext && node->name->is(Kind::StringLiteral))
        grammarErrorOnNode(node->name, Diagnostics::Only_ambient_modules_can_use_quoted_names);
    if (node->name->is(Kind::Identifier)) {
        checkCollisionsForDeclarationName(node, node->name);
        if (!(node->flags & (NodeFlags::Namespace | NodeFlags::GlobalAugmentation)))
            error(
                node->name,
                Diagnostics::
                    A_namespace_declaration_should_not_be_declared_using_the_module_keyword_Please_use_the_namespace_keyword_instead);
    }
    checkExportsOnMergedDeclarations(node);
    Symbol* const symbol = getSymbolOfDeclaration(node);
    if ((symbol->flags & SymbolFlags::ValueModule) && !inAmbientContext &&
        isInstantiatedModule(node, shouldPreserveConstEnums(options)))
        checkInstantiatedNamespace(node, symbol);
    if (!isAmbientExternalModule)
        return;
    if (node->type)
        checkAmbientModuleAttributes(node);
    if (isExternalModuleAugmentation(node)) {
        // What a body that was merged into nothing has is not checked: the module that is missing was reported.
        if ((isGlobalAugmentation || (symbol->flags & SymbolFlags::Transient)) && node->body)
            for (Node* statement : node->body->list)
                checkModuleAugmentationElement(statement);
    } else if (isGlobalAugmentation) {
        error(
            node->name,
            Diagnostics::
                Augmentations_for_the_global_scope_can_only_be_directly_nested_in_external_modules_or_ambient_module_declarations);
    } else if (!isGlobalSourceFile(node->parent)) {
        error(node->name,
              Diagnostics::Ambient_modules_cannot_be_nested_in_other_modules_or_namespaces);
    } else if (isExternalModuleNameRelative(str(node->name->text))) {
        error(node->name,
              Diagnostics::Ambient_module_declaration_cannot_specify_relative_module_name);
    }
}

/// "with { type: "css" }" of 'declare module "*.css"'.
void Checker::checkAmbientModuleAttributes(Node* node)
{
    Node* const attributes = node->type;
    checkSourceElement(attributes);
    checkImportAttributesType(attributes);
    if (isExternalModuleAugmentation(node))
        error(attributes, Diagnostics::Import_attributes_are_not_allowed_on_a_module_augmentation);
    else if (str(node->name->text).find('*') == std::string_view::npos)
        error(node->name,
              Diagnostics::
                  An_ambient_module_declaration_with_import_attributes_must_use_a_pattern_name_with_an_Asterisk_character);
    for (const Node* member : attributes->list) {
        const Node* const name = member->name;
        if (!member->is(Kind::PropertySignature))
            error(member, Diagnostics::An_import_attributes_type_may_only_contain_property_signatures);
        else if (hasSyntacticModifier(member, ModifierFlags::Readonly))
            error(member->modifiers[0], Diagnostics::An_import_attributes_property_cannot_have_a_readonly_modifier);
        else if (hasQuestionToken(member))
            error(member, Diagnostics::An_import_attributes_property_cannot_be_optional);
        else if (!name->is(Kind::Identifier) && !name->is(Kind::StringLiteral))
            error(name, Diagnostics::An_import_attributes_property_must_have_a_string_literal_or_identifier_name);
        else if (str(name->text) == "resolution-mode")
            error(name, Diagnostics::_0_is_not_a_valid_key_for_an_import_attributes_type, {name->text});
        else if (!member->type)
            error(member, Diagnostics::An_import_attributes_property_must_have_a_type_annotation);
        else if (!member->type->is(Kind::LiteralType) || !member->type->expression->is(Kind::StringLiteral))
            error(member->type, Diagnostics::An_import_attributes_property_must_have_a_string_literal_type_annotation);
        else
            continue;
        break;  // one error is enough
    }
}

/// A namespace that is a value at run time.
void Checker::checkInstantiatedNamespace(Node* node, Symbol* symbol)
{
    SourceFile* const file = getSourceFileOfNode(node);
    if (isTrue(options.erasableSyntaxOnly))
        error(node->name,
              Diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
    if (getIsolatedModules(options) && !file->externalModuleIndicator)
        // Another file cannot be known to have the same namespace.
        error(
            node->name,
            Diagnostics::
                Namespaces_are_not_allowed_in_global_script_files_when_0_is_enabled_If_this_file_is_not_intended_to_be_a_global_script_set_moduleDetection_to_force_or_add_an_empty_export_statement,
            {getIsolatedModulesLikeFlagName()});
    if (symbol->declarations.size() > 1)
        for (const Node* d : symbol->declarations) {
            if (!(d->is(Kind::ClassDeclaration) ||
                  (d->is(Kind::FunctionDeclaration) && nodeIsPresent(d->body))) ||
                isInAmbientContext(d))
                continue;
            if (file != getSourceFileOfNode(d))
                error(
                    node->name,
                    Diagnostics::
                        A_namespace_declaration_cannot_be_in_a_different_file_from_a_class_or_function_with_which_it_is_merged);
            else if (node->pos < d->pos)
                error(
                    node->name,
                    Diagnostics::
                        A_namespace_declaration_cannot_be_located_prior_to_a_class_or_function_with_which_it_is_merged);
            break;
        }
    if (isTrue(options.verbatimModuleSyntax) && node->parent->is(Kind::SourceFile) &&
        program.getEmitModuleFormatOfFile(file) == ModuleKind::CommonJS)
        for (const Node* modifier : node->modifiers)
            if (modifier->is(Kind::ExportKeyword)) {
                error(
                    modifier,
                    Diagnostics::
                        A_top_level_export_modifier_cannot_be_used_on_value_declarations_in_a_CommonJS_module_when_verbatimModuleSyntax_is_enabled);
                break;
            }
}

void Checker::checkModuleAugmentationElement(Node* node)
{
    switch (node->kind) {
        case Kind::ExportAssignment:
        case Kind::ExportDeclaration:
            grammarErrorOnFirstToken(
                node, Diagnostics::
                          Exports_and_export_assignments_are_not_permitted_in_module_augmentations);
            break;
        case Kind::ImportEqualsDeclaration:
            // "import a = N.x" is allowed, "import a = require()" is not.
            if (isInternalModuleImportEqualsDeclaration(node))
                break;
            [[fallthrough]];
        case Kind::ImportDeclaration:
            grammarErrorOnFirstToken(
                node,
                Diagnostics::
                    Imports_are_not_permitted_in_module_augmentations_Consider_moving_them_to_the_enclosing_external_module);
            break;
        default: break;
    }
}

// ------------------------------------------------------------------ imports and exports ---

namespace {

bool isTopLevelInExternalModuleAugmentation(const Node* node)
{
    return node && node->parent && node->parent->is(Kind::ModuleBlock) &&
           isExternalModuleAugmentation(node->parent->parent);
}

bool isInAmbientExternalModule(const Node* node)
{
    return node->parent->is(Kind::ModuleBlock) && isAmbientModule(node->parent->parent);
}

const Message& getVerbatimModuleSyntaxErrorMessage(const Node* node)
{
    const std::string& fileName = getSourceFileOfNode(node)->fileName;
    const auto endsWith = [&](std::string_view end) {
        return fileName.size() >= end.size() &&
               fileName.compare(fileName.size() - end.size(), end.size(), end) == 0;
    };
    return endsWith(".cts") || endsWith(".cjs")
               ? Diagnostics::
                     ECMAScript_imports_and_exports_cannot_be_written_in_a_CommonJS_file_under_verbatimModuleSyntax
               : Diagnostics::
                     ECMAScript_imports_and_exports_cannot_be_written_in_a_CommonJS_file_under_verbatimModuleSyntax_Adjust_the_type_field_in_the_nearest_package_json_to_make_this_file_an_ECMAScript_module_or_adjust_your_verbatimModuleSyntax_module_and_moduleResolution_settings_in_TypeScript;
}

/// The name an import or export has on the other side: what is before "as".
Node* propertyNameOrName(const Node* specifier)
{
    return specifier->expression ? specifier->expression : specifier->name;
}

}  // namespace

/// Where an "import type" or "export type" of the name is.
void Checker::addTypeOnlyDeclarationRelatedInfo(Diagnostic* diagnostic, Node* typeOnlyDeclaration,
                                                const std::string& name)
{
    if (!typeOnlyDeclaration)
        return;
    const bool isExport = typeOnlyDeclaration->is(Kind::ExportSpecifier) ||
                          typeOnlyDeclaration->is(Kind::ExportDeclaration) ||
                          typeOnlyDeclaration->is(Kind::NamespaceExport);
    addRelatedInfo(diagnostic, createDiagnosticForNode(typeOnlyDeclaration,
                                                       isExport ? Diagnostics::_0_was_exported_here
                                                                : Diagnostics::_0_was_imported_here,
                                                       {name}));
}

bool Checker::checkExternalImportOrExportDeclaration(Node* node)
{
    Node* const moduleName = getExternalModuleName(node);
    if (!moduleName || nodeIsMissing(moduleName))
        return false;
    if (!moduleName->is(Kind::StringLiteral)) {
        error(moduleName, Diagnostics::String_literal_expected);
        return false;
    }
    const bool inAmbientExternalModule = isInAmbientExternalModule(node);
    if (!node->parent->is(Kind::SourceFile) && !inAmbientExternalModule) {
        error(moduleName,
              node->is(Kind::ExportDeclaration)
                  ? Diagnostics::Export_declarations_are_not_permitted_in_a_namespace
                  : Diagnostics::Import_declarations_in_a_namespace_cannot_reference_a_module);
        return false;
    }
    // In an augmentation the import itself is the error, and checkModuleDeclaration reports it.
    if (inAmbientExternalModule && isExternalModuleNameRelative(str(moduleName->text)) &&
        !isTopLevelInExternalModuleAugmentation(node)) {
        error(
            node,
            Diagnostics::
                Import_or_export_declaration_in_an_ambient_module_declaration_cannot_reference_module_through_relative_module_name);
        return false;
    }
    return node->is(Kind::ImportEqualsDeclaration) || !node->initializer ||
           checkImportAttributeValues(node->initializer);
}

bool Checker::checkImportAttributeValues(Node* attributes)
{
    bool hasError = false;
    for (Node* attribute : attributes->list)
        if (!attribute->initializer->is(Kind::StringLiteral)) {
            hasError = true;
            error(attribute->initializer,
                  Diagnostics::Import_attribute_values_must_be_string_literal_expressions);
        }
    return !hasError;
}

void Checker::checkAliasSymbol(Node* node)
{
    Symbol* symbol = getSymbolOfDeclaration(node);
    Symbol* const target = resolveAlias(symbol);
    if (target == unknownSymbol)
        return;
    // The local symbol has the flags of every other declaration of that name: what the target must not have as well.
    symbol = getMergedSymbol(symbol->exportSymbol ? symbol->exportSymbol : symbol);
    const bool isTypeOnly = isTypeOnlyImportOrExportDeclaration(node);
    SourceFile* const file = getSourceFileOfNode(node);
    const std::uint32_t targetFlags = getSymbolFlags(target);
    if (isInJSFile(node) && !(targetFlags & SymbolFlags::Value) && !isTypeOnly) {
        Node* const errorNode = isImportOrExportSpecifier(node) || node->is(Kind::BindingElement) ? propertyNameOrName(node)
                                : node->name                                                     ? node->name
                                                                                                 : node;
        if (node->is(Kind::ExportSpecifier)) {
            error(errorNode,
                  Diagnostics::Types_cannot_appear_in_export_declarations_in_JavaScript_files);
            return;
        }
        const Node* declaration = findAncestor(node, [](Node* n) {
            return n->is(Kind::ImportDeclaration) || n->is(Kind::ImportEqualsDeclaration) || n->is(Kind::VariableDeclaration);
        });
        // (A variable is one of "const { x } = require("./y")".)
        const Node* specifier = !declaration                              ? nullptr
                                : declaration->is(Kind::VariableDeclaration) ? declaration->initializer->list[0]
                                                                             : getExternalModuleName(declaration);
        const std::string imported(
            str(errorNode->is(Kind::Identifier) ? errorNode->text : symbol->escapedName));
        const std::string module(specifier && isStringLiteralLike(specifier)
                                     ? str(specifier->text)
                                     : std::string_view("..."));
        error(
            errorNode,
            Diagnostics::
                _0_is_a_type_and_cannot_be_imported_in_JavaScript_files_Use_1_in_a_JSDoc_type_annotation,
            {imported, "import(\"" + module + "\")" + (node->is(Kind::ImportSpecifier) ? "." + imported : std::string())});
        return;
    }
    const std::uint32_t excludedMeanings =
        ((symbol->flags & (SymbolFlags::Value | SymbolFlags::ExportValue))
             ? std::uint32_t(SymbolFlags::Value)
             : 0u) |
        ((symbol->flags & SymbolFlags::Type) ? std::uint32_t(SymbolFlags::Type) : 0u) |
        ((symbol->flags & SymbolFlags::Namespace) ? std::uint32_t(SymbolFlags::Namespace) : 0u);
    if (targetFlags & excludedMeanings) {
        error(node,
              node->is(Kind::ExportSpecifier)
                  ? Diagnostics::Export_declaration_conflicts_with_exported_declaration_of_0
                  : Diagnostics::Import_declaration_conflicts_with_local_declaration_of_0,
              {symbolToString(symbol)});
    } else if (!node->is(Kind::ExportSpecifier) && isTrue(options.isolatedModules) &&
               !isPartOfTypeOnlyImportOrExportDeclaration(node) && !isTypeOnly &&
               (symbol->flags & (SymbolFlags::Value | SymbolFlags::ExportValue))) {
        // A compiler that sees one file would take the import for a value.
        error(
            node,
            Diagnostics::
                Import_0_conflicts_with_local_value_so_must_be_declared_with_a_type_only_import_when_isolatedModules_is_enabled,
            {symbolToString(symbol), getIsolatedModulesLikeFlagName()});
    }
    if (getIsolatedModules(options) && !isTypeOnly && !isInAmbientContext(node))
        checkAliasSymbolIsolated(node, symbol, target, targetFlags, file);
}

/// What a compiler that sees one file at a time must be told: which imports and exports are types.
void Checker::checkAliasSymbolIsolated(Node* node, Symbol* symbol, Symbol* target,
                                       std::uint32_t targetFlags, SourceFile* file)
{
    const bool verbatimModuleSyntax = isTrue(options.verbatimModuleSyntax);
    Node* const typeOnlyAlias = getTypeOnlyAliasDeclaration(symbol);
    const bool isType = !(targetFlags & SymbolFlags::Value);
    if (isType || typeOnlyAlias) {
        switch (node->kind) {
            case Kind::ImportClause:
            case Kind::ImportSpecifier:
            case Kind::ImportEqualsDeclaration:
                if (verbatimModuleSyntax) {
                    const Message& message =
                        isInternalModuleImportEqualsDeclaration(node)
                            ? Diagnostics::
                                  An_import_alias_cannot_resolve_to_a_type_or_type_only_declaration_when_verbatimModuleSyntax_is_enabled
                        : isType
                            ? Diagnostics::
                                  _0_is_a_type_and_must_be_imported_using_a_type_only_import_when_verbatimModuleSyntax_is_enabled
                            : Diagnostics::
                                  _0_resolves_to_a_type_only_declaration_and_must_be_imported_using_a_type_only_import_when_verbatimModuleSyntax_is_enabled;
                    const std::string name(str(
                        (node->is(Kind::ImportSpecifier) ? propertyNameOrName(node) : node->name)
                            ->text));
                    addTypeOnlyDeclarationRelatedInfo(error(node, message, {name}),
                                                      isType ? nullptr : typeOnlyAlias, name);
                }
                if (isType && node->is(Kind::ImportEqualsDeclaration) &&
                    hasEffectiveModifier(node, ModifierFlags::Export))
                    error(
                        node,
                        Diagnostics::
                            Cannot_use_export_import_on_a_type_or_type_only_namespace_when_0_is_enabled,
                        {getIsolatedModulesLikeFlagName()});
                break;
            case Kind::ExportSpecifier:
                // "import type { A } from './a'; export { A }" is allowed: this file alone says that the export is a type.
                if (verbatimModuleSyntax || !typeOnlyAlias ||
                    getSourceFileOfNode(typeOnlyAlias) != file) {
                    const std::string name(str(propertyNameOrName(node)->text));
                    Diagnostic* const diagnostic =
                        isType
                            ? error(
                                  node,
                                  Diagnostics::
                                      Re_exporting_a_type_when_0_is_enabled_requires_using_export_type,
                                  {getIsolatedModulesLikeFlagName()})
                            : error(
                                  node,
                                  Diagnostics::
                                      _0_resolves_to_a_type_only_declaration_and_must_be_re_exported_using_a_type_only_re_export_when_1_is_enabled,
                                  {name, getIsolatedModulesLikeFlagName()});
                    addTypeOnlyDeclarationRelatedInfo(diagnostic, isType ? nullptr : typeOnlyAlias,
                                                      name);
                }
                break;
            default: break;
        }
    }
    const bool isCommonJS = program.getEmitModuleFormatOfFile(file) == ModuleKind::CommonJS;
    if (verbatimModuleSyntax && !node->is(Kind::ImportEqualsDeclaration) && !isInJSFile(node) &&
        isCommonJS)
        error(node, getVerbatimModuleSyntaxErrorMessage(node));
    else if (moduleKind == ModuleKind::Preserve && !node->is(Kind::ImportEqualsDeclaration) &&
             !node->is(Kind::VariableDeclaration) && !node->is(Kind::BindingElement) && isCommonJS)
        error(
            node,
            Diagnostics::
                ECMAScript_module_syntax_is_not_allowed_in_a_CommonJS_module_when_module_is_set_to_preserve);
    if (verbatimModuleSyntax && (targetFlags & SymbolFlags::ConstEnum) &&
        target->valueDeclaration && isInAmbientContext(target->valueDeclaration))
        error(node, Diagnostics::Cannot_access_ambient_const_enums_when_0_is_enabled,
              {getIsolatedModulesLikeFlagName()});
}

void Checker::checkModuleExportName(Node* name, bool allowStringLiteral)
{
    if (!name || !name->is(Kind::StringLiteral))
        return;
    if (!allowStringLiteral)
        grammarErrorOnNode(name, Diagnostics::Identifier_expected);
    else if (moduleKind == ModuleKind::ES2015 || moduleKind == ModuleKind::ES2020)
        grammarErrorOnNode(
            name,
            Diagnostics::
                String_literal_import_and_export_names_are_not_supported_when_the_module_flag_is_set_to_es2015_or_es2020);
}

void Checker::checkImportBinding(Node* node)
{
    checkCollisionsForDeclarationName(node, node->name);
    checkAliasSymbol(node);
    if (node->is(Kind::ImportSpecifier)) {
        checkModuleExportName(node->expression);
        if (str(propertyNameOrName(node)->text) == "default" && writesRequire(node))
            checkExternalEmitHelpers(node, EmitHelpers::ImportDefault);
    }
}

/// "with { type: "json" }" of an import or an export.
void Checker::checkImportAttributes(Node* declaration)
{
    Node* const node = declaration->initializer;
    if (!node)
        return;
    checkImportAttributesType(node);
    const bool isTypeOnly = declaration->is(Kind::ImportDeclaration)
                                ? declaration->body && declaration->body->op == Kind::TypeKeyword
                                : declaration->op == Kind::TypeKeyword;
    const ModuleFormat override = getResolutionModeOverride(node, /*reportErrors*/ isTypeOnly);
    if (isTypeOnly)
        return;  // what follows is about attributes that reach the program that runs
    if (!((moduleKind >= ModuleKind::Node18 && moduleKind <= ModuleKind::NodeNext) ||
          moduleKind == ModuleKind::Preserve || moduleKind == ModuleKind::ESNext)) {
        grammarErrorOnNode(
            node,
            Diagnostics::
                Import_attributes_are_only_supported_when_the_module_option_is_set_to_esnext_node18_node20_nodenext_or_preserve);
        return;
    }
    if (declaration->expression &&
        program.getEmitSyntaxForUsageLocation(getSourceFileOfNode(declaration),
                                              declaration->expression) == ModuleFormat::CommonJS) {
        grammarErrorOnNode(
            node,
            Diagnostics::
                Import_attributes_are_not_allowed_on_statements_that_compile_to_CommonJS_require_calls);
        return;
    }
    if (override != ModuleFormat::None)
        grammarErrorOnNode(node,
                           Diagnostics::resolution_mode_can_only_be_set_for_type_only_imports);
}

/// "node" is ImportAttributes, or the type literal of an ambient module.
void Checker::checkImportAttributesType(Node* node)
{
    Type* const importAttributesType = getGlobalImportAttributesType(/*reportErrors*/ true);
    if (importAttributesType != emptyObjectType)
        checkTypeAssignableTo(node->is(Kind::TypeLiteral) ? getTypeFromTypeNode(node) : getTypeFromImportAttributes(node),
                              getNullableType(importAttributesType, TypeFlags::Undefined), node);
}

Type* Checker::getTypeFromImportAttributes(Node* node)
{
    NodeLinks& links = getNodeLinks(node);
    if (!links.resolvedType) {
        Symbol* const symbol =
            createSymbol(SymbolFlags::ObjectLiteral, InternalSymbolName::ImportAttributes);
        SymbolTable* const members = createSymbolTable();
        for (Node* attribute : node->list) {
            Symbol* const member = createProperty(
                attribute->name->text,
                getRegularTypeOfLiteralType(checkExpressionCached(attribute->initializer)));
            member->parent = symbol;
            members->set(member->escapedName, member);
        }
        Type* const type = createAnonymousType(symbol, members, {}, {}, {});
        type->objectFlags |= ObjectFlags::ObjectLiteral | ObjectFlags::NonInferrableType;
        getNodeLinks(node).resolvedType = type;
        return type;
    }
    return links.resolvedType;
}

void Checker::checkImportDeclaration(Node* node)
{
    if (checkGrammarModuleElementContext(
            node,
            isInJSFile(node)
                ? Diagnostics::An_import_declaration_can_only_be_used_at_the_top_level_of_a_module
                : Diagnostics::
                      An_import_declaration_can_only_be_used_at_the_top_level_of_a_namespace_or_module))
        return;
    if (!checkGrammarModifiers(node) && !node->modifiers.empty())
        grammarErrorOnFirstToken(node, Diagnostics::An_import_declaration_cannot_have_modifiers);
    if (checkExternalImportOrExportDeclaration(node)) {
        Node* const importClause = node->body;
        // "@import" of a comment may have both a default import and named ones.
        if (importClause &&
            ((node->flags & NodeFlags::Reparsed) || !checkGrammarImportClause(importClause))) {
            Symbol* resolvedModule = nullptr;
            if (importClause->name) {
                checkImportBinding(importClause);
                if (writesRequire(node) && !(importClause->body && importClause->body->is(Kind::NamespaceImport)))
                    checkExternalEmitHelpers(node, EmitHelpers::ImportDefault);
            }
            if (Node* const namedBindings = importClause->body) {
                if (namedBindings->is(Kind::NamespaceImport)) {
                    checkImportBinding(namedBindings);
                    if (writesRequire(node))
                        checkExternalEmitHelpers(node, EmitHelpers::ImportStar);
                } else {
                    resolvedModule = resolveExternalModuleName(node, node->expression);
                    if (resolvedModule)
                        for (Node* element : namedBindings->list)
                            checkImportBinding(element);
                }
            }
            if (importClause->op != Kind::TypeKeyword && moduleKind >= ModuleKind::Node18 &&
                moduleKind <= ModuleKind::NodeNext &&
                isOnlyImportableAsDefault(node->expression, resolvedModule) &&
                !hasTypeJsonImportAttribute(node))
                error(
                    node->expression,
                    Diagnostics::
                        Importing_a_JSON_file_into_an_ECMAScript_module_requires_a_type_Colon_json_import_attribute_when_module_is_set_to_0,
                    {moduleKindName(moduleKind)});
        } else if (noUncheckedSideEffectImports && !importClause) {
            resolveExternalModuleName(node, node->expression);
        }
    }
    checkImportAttributes(node);
}

bool Checker::hasTypeJsonImportAttribute(const Node* node)
{
    if (node->initializer)
        for (const Node* attribute : node->initializer->list)
            if (str(attribute->name->text) == "type" &&
                isStringLiteralLike(attribute->initializer) &&
                str(attribute->initializer->text) == "json")
                return true;
    return false;
}

void Checker::checkImportEqualsDeclaration(Node* node)
{
    if (checkGrammarModuleElementContext(
            node,
            isInJSFile(node)
                ? Diagnostics::An_import_declaration_can_only_be_used_at_the_top_level_of_a_module
                : Diagnostics::
                      An_import_declaration_can_only_be_used_at_the_top_level_of_a_namespace_or_module))
        return;
    checkGrammarModifiers(node);
    if (isTrue(options.erasableSyntaxOnly) && !isInAmbientContext(node))
        error(node, Diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
    if (!isInternalModuleImportEqualsDeclaration(node) &&
        !checkExternalImportOrExportDeclaration(node))
        return;
    checkImportBinding(node);
    if (hasSyntacticModifier(node, ModifierFlags::Export) && !isInAmbientContext(node))
        markAliasSymbolAsReferenced(getSymbolOfDeclaration(node));
    if (node->type->is(Kind::ExternalModuleReference)) {
        if (moduleKind >= ModuleKind::ES2015 && moduleKind <= ModuleKind::ESNext &&
            node->op != Kind::TypeKeyword && !isInAmbientContext(node))
            grammarErrorOnNode(
                node,
                Diagnostics::
                    Import_assignment_cannot_be_used_when_targeting_ECMAScript_modules_Consider_using_import_Asterisk_as_ns_from_mod_import_a_from_mod_import_d_from_mod_or_another_module_format_instead);
        return;
    }
    Symbol* const target = resolveAlias(getSymbolOfDeclaration(node));
    if (target != unknownSymbol) {
        const std::uint32_t targetFlags = getSymbolFlags(target);
        if (targetFlags & SymbolFlags::Value) {
            // The alias of a value needs its namespace at run time: a local value of the same name would hide it.
            Node* const moduleName = getFirstIdentifier(node->type);
            Symbol* const resolved =
                resolveEntityName(moduleName, SymbolFlags::Value | SymbolFlags::Namespace);
            if (resolved && !(resolved->flags & SymbolFlags::Namespace))
                error(moduleName,
                      Diagnostics::Module_0_is_hidden_by_a_local_declaration_with_the_same_name,
                      {declarationNameToString(moduleName)});
        }
        if (targetFlags & SymbolFlags::Type)
            checkTypeNameIsReserved(node->name, Diagnostics::Import_name_cannot_be_0);
    }
    if (node->op == Kind::TypeKeyword)
        grammarErrorOnNode(node, Diagnostics::An_import_alias_cannot_use_import_type);
}

void Checker::checkExportDeclaration(Node* node)
{
    if (checkGrammarModuleElementContext(
            node,
            isInJSFile(node)
                ? Diagnostics::An_export_declaration_can_only_be_used_at_the_top_level_of_a_module
                : Diagnostics::
                      An_export_declaration_can_only_be_used_at_the_top_level_of_a_namespace_or_module))
        return;
    if (!checkGrammarModifiers(node) && getSyntacticModifierFlags(node))
        grammarErrorOnFirstToken(node, Diagnostics::An_export_declaration_cannot_have_modifiers);
    checkGrammarExportDeclaration(node);
    if (!node->expression || checkExternalImportOrExportDeclaration(node)) {
        if (node->body && !node->body->is(Kind::NamespaceExport)) {
            for (Node* specifier : node->body->list)
                checkExportSpecifier(specifier);
            const bool inAmbientExternalModule = isInAmbientExternalModule(node);
            const bool inAmbientNamespaceDeclaration =
                !inAmbientExternalModule && node->parent->is(Kind::ModuleBlock) &&
                !node->expression && isInAmbientContext(node);
            if (!node->parent->is(Kind::SourceFile) && !inAmbientExternalModule &&
                !inAmbientNamespaceDeclaration)
                error(node, Diagnostics::Export_declarations_are_not_permitted_in_a_namespace);
        } else {
            Symbol* const moduleSymbol = resolveExternalModuleName(node, node->expression);
            if (moduleSymbol && hasExportAssignmentSymbol(moduleSymbol)) {
                error(node->expression,
                      Diagnostics::Module_0_uses_export_and_cannot_be_used_with_export_Asterisk,
                      {symbolToString(moduleSymbol)});
            } else if (node->body) {
                checkAliasSymbol(node->body);
                checkModuleExportName(node->body->name);
            }
            if (writesRequire(node))
                checkExternalEmitHelpers(node, node->body ? EmitHelpers::ImportStar : EmitHelpers::ExportStar);
        }
    }
    checkImportAttributes(node);
}

void Checker::checkExportSpecifier(Node* node)
{
    checkAliasSymbol(node);
    const bool hasModuleSpecifier = node->parent->parent->expression != nullptr;
    checkModuleExportName(node->expression, hasModuleSpecifier);
    checkModuleExportName(node->name);
    Node* const exportedName = propertyNameOrName(node);
    if (hasModuleSpecifier) {
        if (str(exportedName->text) == "default" && writesRequire(node))
            checkExternalEmitHelpers(node, EmitHelpers::ImportDefault);
        return;
    }
    if (exportedName->is(Kind::StringLiteral))
        return;  // "export { "x" }" is an error of the grammar
    Symbol* const symbol = resolveName(
        exportedName, exportedName->text,
        SymbolFlags::Value | SymbolFlags::Type | SymbolFlags::Namespace | SymbolFlags::Alias,
        nullptr, /*isUse*/ true);
    if (symbol && (symbol == undefinedSymbol || symbol == globalThisSymbol ||
                   (!symbol->declarations.empty() &&
                    isGlobalSourceFile(getDeclarationContainer(symbol->declarations[0])))))
        error(exportedName,
              Diagnostics::Cannot_export_0_Only_local_declarations_can_be_exported_from_a_module,
              {exportedName->text});
    else if (!isTypeOnlyExportDeclaration(node) && !isInAmbientContext(node)) {
        // What is exported is a use of a value.
        if (!symbol)
            checkExpressionCached(exportedName);
        else if ((symbol->flags & SymbolFlags::Alias) && !(symbol->flags & SymbolFlags::Value))
            markAliasSymbolAsReferenced(symbol);
    }
}

void Checker::checkExportAssignment(Node* node)
{
    const bool isExportEquals = node->token != nullptr;
    // (Always, so that the names in it are resolved also where the statement must not be.)
    Type* const expressionType = checkExpressionCached(node->expression);
    if (checkGrammarModuleElementContext(
            node,
            isExportEquals
                ? Diagnostics::
                      An_export_assignment_must_be_at_the_top_level_of_a_file_or_module_declaration
                : Diagnostics::
                      A_default_export_must_be_at_the_top_level_of_a_file_or_module_declaration))
        return;
    const bool isAmbient = isInAmbientContext(node);
    if (isTrue(options.erasableSyntaxOnly) && isExportEquals && !isAmbient)
        error(node, Diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
    Node* const container =
        node->parent->is(Kind::SourceFile) ? node->parent : node->parent->parent;
    if (container->is(Kind::ModuleDeclaration) && !isAmbientModule(container)) {
        error(node,
              isExportEquals
                  ? Diagnostics::An_export_assignment_cannot_be_used_in_a_namespace
                  : Diagnostics::A_default_export_can_only_be_used_in_an_ECMAScript_style_module);
        return;
    }
    if (!checkGrammarModifiers(node) && getEffectiveModifierFlags(node))
        grammarErrorOnFirstToken(node, Diagnostics::An_export_assignment_cannot_have_modifiers);

    SourceFile* const file = getSourceFileOfNode(node);
    const bool isIllegalExportDefaultInCJS =
        !isExportEquals && !isAmbient && isTrue(options.verbatimModuleSyntax) &&
        program.getEmitModuleFormatOfFile(file) == ModuleKind::CommonJS;
    Node* const id = node->expression;
    Symbol* const sym =
        id->is(Kind::Identifier)
            ? getExportSymbolOfValueSymbolIfExported(resolveEntityName(
                  id, SymbolFlags::All, /*ignoreErrors*/ true, /*dontResolveAlias*/ true, node))
            : nullptr;
    if (sym)
        checkExportedIdentifier(node, id, sym, isExportEquals,
                                !isIllegalExportDefaultInCJS && !isAmbient);
    if (isIllegalExportDefaultInCJS)
        error(node, getVerbatimModuleSyntaxErrorMessage(node));
    checkExternalModuleExports(container);
    if (Node* const typeAnnotationNode = getEffectiveTypeAnnotationNode(node))
        checkTypeAssignableToAndOptionallyElaborate(expressionType, getTypeFromTypeNode(typeAnnotationNode),
                                                    node->expression, node->expression);
    if (isAmbient && !isEntityNameExpression(id))
        grammarErrorOnNode(
            id,
            Diagnostics::
                The_expression_of_an_export_assignment_must_be_an_identifier_or_qualified_name_in_an_ambient_context);
    if (isExportEquals && moduleKind >= ModuleKind::ES2015 && moduleKind != ModuleKind::Preserve) {
        const ModuleFormat format = program.getImpliedNodeFormatForEmit(file);
        if (isAmbient ? format == ModuleFormat::ESM : format != ModuleFormat::CommonJS)
            grammarErrorOnNode(
                node,
                Diagnostics::
                    Export_assignment_cannot_be_used_when_targeting_ECMAScript_modules_Consider_using_export_default_or_another_module_format_instead);
    }
}

/// "export = x" and "export default x": "x" is a value, or a type that is exported.
void Checker::checkExportedIdentifier(Node* node, Node* id, Symbol* sym, bool isExportEquals,
                                      bool reachesOutput)
{
    markSymbolReferenced(sym, SymbolFlags::All);
    Node* const typeOnlyDeclaration = getTypeOnlyAliasDeclaration(sym, SymbolFlags::Value);
    const bool verbatimModuleSyntax = isTrue(options.verbatimModuleSyntax);
    const std::string name(str(id->text));
    if (getSymbolFlags(sym) & SymbolFlags::Value) {
        if (reachesOutput && verbatimModuleSyntax && typeOnlyDeclaration)
            error(
                id,
                isExportEquals
                    ? Diagnostics::
                          An_export_declaration_must_reference_a_real_value_when_verbatimModuleSyntax_is_enabled_but_0_resolves_to_a_type_only_declaration
                    : Diagnostics::
                          An_export_default_must_reference_a_real_value_when_verbatimModuleSyntax_is_enabled_but_0_resolves_to_a_type_only_declaration,
                {name});
    } else if (reachesOutput && verbatimModuleSyntax) {
        error(
            id,
            isExportEquals
                ? Diagnostics::
                      An_export_declaration_must_reference_a_value_when_verbatimModuleSyntax_is_enabled_but_0_only_refers_to_a_type
                : Diagnostics::
                      An_export_default_must_reference_a_value_when_verbatimModuleSyntax_is_enabled_but_0_only_refers_to_a_type,
            {name});
    }
    if (!reachesOutput || !getIsolatedModules(options) || (sym->flags & SymbolFlags::Value))
        return;
    const char* const flagName = getIsolatedModulesLikeFlagName();
    const std::uint32_t nonLocalMeanings =
        getSymbolFlags(sym, /*excludeTypeOnlyMeanings*/ false, /*excludeLocalMeanings*/ true);
    const bool isTypeOnlyElsewhere =
        !typeOnlyDeclaration ||
        getSourceFileOfNode(typeOnlyDeclaration) != getSourceFileOfNode(node);
    if ((sym->flags & SymbolFlags::Alias) && (nonLocalMeanings & SymbolFlags::Type) &&
        !(nonLocalMeanings & SymbolFlags::Value) && isTypeOnlyElsewhere)
        // "import { SomeType } from './a'; export default SomeType;"
        error(
            id,
            isExportEquals
                ? Diagnostics::
                      _0_resolves_to_a_type_and_must_be_marked_type_only_in_this_file_before_re_exporting_when_1_is_enabled_Consider_using_import_type_where_0_is_imported
                : Diagnostics::
                      _0_resolves_to_a_type_and_must_be_marked_type_only_in_this_file_before_re_exporting_when_1_is_enabled_Consider_using_export_type_0_as_default,
            {name, flagName});
    else if (typeOnlyDeclaration && isTypeOnlyElsewhere)
        addTypeOnlyDeclarationRelatedInfo(
            error(
                id,
                isExportEquals
                    ? Diagnostics::
                          _0_resolves_to_a_type_only_declaration_and_must_be_marked_type_only_in_this_file_before_re_exporting_when_1_is_enabled_Consider_using_import_type_where_0_is_imported
                    : Diagnostics::
                          _0_resolves_to_a_type_only_declaration_and_must_be_marked_type_only_in_this_file_before_re_exporting_when_1_is_enabled_Consider_using_export_type_0_as_default,
                {name, flagName}),
            typeOnlyDeclaration, name);
}

/// "node" is a file or a "declare module". Its exports are checked once.
void Checker::checkExternalModuleExports(Node* node)
{
    Symbol* const moduleSymbol = getSymbolOfDeclaration(node);
    if (!moduleSymbol || !exportsChecked.insert(moduleSymbol).second)
        return;
    Symbol* const exportEqualsSymbol =
        moduleSymbol->exports ? moduleSymbol->exports->get(InternalSymbolName::ExportEquals)
                              : nullptr;
    if (exportEqualsSymbol) {
        // An error when the module exports values too, or types where what it exports has types itself.
        const auto exportsSome = [this](const Symbol* symbol, std::uint32_t flags) {
            return symbol->exports && std::any_of(symbol->exports->begin(), symbol->exports->end(), [&](const auto& e) {
                       return e.first != InternalSymbolName::ExportEquals && (getSymbolFlags(e.second) & flags);
                   });
        };
        const Symbol* const target =
            (exportEqualsSymbol->flags & SymbolFlags::NamespaceModule) && (exportEqualsSymbol->flags & SymbolFlags::Alias)
                ? resolveAlias(exportEqualsSymbol)
                : nullptr;
        const bool hasConflict = exportsSome(moduleSymbol, SymbolFlags::Value) ||
                                 (target && (target->flags & SymbolFlags::Namespace) &&
                                  exportsSome(target, SymbolFlags::Type | SymbolFlags::Namespace));
        Node* declaration = getDeclarationOfAliasSymbol(exportEqualsSymbol);
        if (!declaration)
            declaration = exportEqualsSymbol->valueDeclaration;
        if (hasConflict && declaration &&
            !isTopLevelInExternalModuleAugmentation(declaration))
            error(declaration,
                  Diagnostics::
                      An_export_assignment_cannot_be_used_in_a_module_with_other_exported_elements);
    }
    const SymbolTable* const exports = getExportsOfModule(moduleSymbol);
    if (!exports)
        return;
    const auto isNotOverload = [](const Node* d) {
        return (!d->is(Kind::FunctionDeclaration) && !d->is(Kind::MethodDeclaration)) || d->body;
    };
    for (const auto& e : *exports) {
        const Symbol* const symbol = e.second;
        // Namespaces, enums, interfaces and overloads may have many declarations.
        if (e.first == InternalSymbolName::ExportStar ||
            (symbol->flags & (SymbolFlags::Namespace | SymbolFlags::Enum)))
            continue;
        std::size_t count = 0;
        bool isDuplicatedCommonJSExport = true;
        for (const Node* d : symbol->declarations) {
            count += isNotOverload(d) && !isAccessor(d) && !d->is(Kind::InterfaceDeclaration);
            // "exports.x = 1; exports.x = 2;" is an assignment.
            isDuplicatedCommonJSExport =
                isDuplicatedCommonJSExport && getAssignmentDeclarationKind(d) == AssignmentDeclarationKind::ExportsProperty;
        }
        // A type alias and a value may have the same name.
        if (((symbol->flags & SymbolFlags::TypeAlias) && count <= 2) || count <= 1 ||
            isDuplicatedCommonJSExport)
            continue;
        // The first byte of a name that no program can write is no text.
        std::string name(str(e.first));
        if (!name.empty() && name[0] == '\xFE')
            name.replace(0, 1, "\xEF\xBF\xBD");
        for (Node* d : symbol->declarations)
            if (isNotOverload(d))
                error(d, Diagnostics::Cannot_redeclare_exported_variable_0, {name});
    }
}

// ------------------------------------------------------------------ what is never used ---

void Checker::registerForUnusedIdentifiersCheck(Node* node)
{
    if (isTrue(options.noUnusedLocals) || isTrue(options.noUnusedParameters))
        allPotentiallyUnusedIdentifiers[getSourceFileOfNode(node)].push_back(node);
}

void Checker::checkUnusedIdentifiers(const PoolVector<Node*>& potentiallyUnusedIdentifiers)
{
    for (Node* node : potentiallyUnusedIdentifiers) {
        switch (node->kind) {
            case Kind::ClassDeclaration:
            case Kind::ClassExpression:
                checkUnusedClassMembers(node);
                checkUnusedTypeParameters(node);
                break;
            case Kind::SourceFile:
            case Kind::ModuleDeclaration:
            case Kind::ClassStaticBlockDeclaration:
            case Kind::Block:
            case Kind::CaseBlock:
            case Kind::ForStatement:
            case Kind::ForInStatement:
            case Kind::ForOfStatement: checkUnusedLocalsAndParameters(node); break;
            case Kind::Constructor:
            case Kind::FunctionExpression:
            case Kind::FunctionDeclaration:
            case Kind::ArrowFunction:
            case Kind::MethodDeclaration:
            case Kind::GetAccessor:
            case Kind::SetAccessor:
                // Only what has a body can use its parameters.
                if (node->body)
                    checkUnusedLocalsAndParameters(node);
                checkUnusedTypeParameters(node);
                break;
            case Kind::MethodSignature:
            case Kind::CallSignature:
            case Kind::ConstructSignature:
            case Kind::FunctionType:
            case Kind::ConstructorType:
            case Kind::TypeAliasDeclaration:
            case Kind::InterfaceDeclaration: checkUnusedTypeParameters(node); break;
            case Kind::InferType: {
                Node* const typeParameter = node->name;
                if (!isIdentifierThatStartsWithUnderscore(typeParameter->name) &&
                    !symbolReferenced(getSymbolOfDeclaration(typeParameter),
                                      SymbolFlags::TypeParameter))
                    reportUnused(typeParameter, typeParameter->name, UnusedKind::Parameter,
                                 Diagnostics::_0_is_declared_but_never_used,
                                 {typeParameter->name->text});
                break;
            }
            default: break;
        }
    }
}

/// Reports at "location" when the option for its kind is on, and "containing" is neither ambient nor broken.
void Checker::reportUnused(const Node* containing, const Node* location, UnusedKind kind,
                           const Message& message, const MessageArgs& args)
{
    if (isInAmbientContext(containing) ||
        (containing->flags & NodeFlags::ThisNodeOrAnySubNodesHasError) ||
        !isTrue(kind == UnusedKind::Local ? options.noUnusedLocals : options.noUnusedParameters))
        return;
    Diagnostic diagnostic = createDiagnosticForNode(location, message, args);
    diagnostic.reportsUnnecessary = true;
    addDiagnostic(std::move(diagnostic));
}

void Checker::checkUnusedClassMembers(Node* node)
{
    for (Node* member : node->list) {
        if (member->is(Kind::Constructor)) {
            for (Node* parameter : member->list)
                if (hasSyntacticModifier(parameter, ModifierFlags::Private) &&
                    !symbolReferenced(getSymbolOfDeclaration(parameter), SymbolFlags::All))
                    reportUnused(parameter, parameter->name, UnusedKind::Local,
                                 Diagnostics::Property_0_is_declared_but_its_value_is_never_read,
                                 {symbolName(parameter->symbol)});
            continue;
        }
        if (!member->is(Kind::MethodDeclaration) && !member->is(Kind::PropertyDeclaration) &&
            !isAccessor(member))
            continue;
        if (member->is(Kind::SetAccessor) && (member->symbol->flags & SymbolFlags::GetAccessor))
            continue;  // reported at the getter
        if (!hasEffectiveModifier(member, ModifierFlags::Private) &&
            !isPrivateIdentifier(member->name))
            continue;
        Symbol* const symbol = getSymbolOfDeclaration(member);
        if (!symbolReferenced(symbol, SymbolFlags::All))
            reportUnused(member, member->name, UnusedKind::Local,
                         Diagnostics::_0_is_declared_but_its_value_is_never_read,
                         {symbolToString(symbol)});
    }
}

void Checker::checkUnusedTypeParameters(Node* node)
{
    const NodeList typeParameters = node->typeParameters;
    // A declaration in another file, which the symbol was merged with, may use them.
    if (typeParameters.empty() || (node->symbol && getMergedSymbol(node->symbol) != node->symbol))
        return;
    PoolVector<Node*> unused;
    for (Node* tp : typeParameters)
        if (!isIdentifierThatStartsWithUnderscore(tp->name) &&
            !symbolReferenced(getSymbolOfDeclaration(tp), SymbolFlags::TypeParameter))
            unused.push_back(tp);
    if (unused.size() > 1 && unused.size() == typeParameters.size()) {
        if (isInAmbientContext(node) || (node->flags & NodeFlags::ThisNodeOrAnySubNodesHasError) ||
            !isTrue(options.noUnusedParameters))
            return;
        // All of them: from "<" to ">". For "@template T, U" of a comment it starts before the "@".
        const char opening = (typeParameters[0]->flags & NodeFlags::Reparsed) ? '@' : '<';
        SourceFile* const file = getSourceFileOfNode(node);
        std::uint32_t start = typeParameters[0]->pos,
                      end = skipTrivia(file->text, typeParameters.back()->end);
        while (start > 0 && file->text[start] != opening)
            --start;
        if (opening == '@' && start > 0)
            --start;
        if (end < file->text.size() && file->text[end] == ',')
            end = skipTrivia(file->text, end + 1);
        Diagnostic diagnostic = createFileDiagnostic(file, start, end + 1 - start,
                                                     Diagnostics::All_type_parameters_are_unused);
        diagnostic.reportsUnnecessary = true;
        addDiagnostic(std::move(diagnostic));
        return;
    }
    for (Node* tp : unused)
        reportUnused(tp, tp, UnusedKind::Parameter, Diagnostics::_0_is_declared_but_never_used,
                     {tp->name->text});
}

namespace {

bool isTypeDeclaration(const Node* node)
{
    switch (node->kind) {
        case Kind::TypeParameter:
        case Kind::ClassDeclaration:
        case Kind::InterfaceDeclaration:
        case Kind::TypeAliasDeclaration:
        case Kind::EnumDeclaration: return true;
        case Kind::ImportClause: return node->op == Kind::TypeKeyword;
        case Kind::ImportSpecifier: return node->parent->parent->op == Kind::TypeKeyword;
        default: return false;
    }
}

Node* importClauseFromImported(Node* declaration)
{
    return declaration->is(Kind::ImportClause)      ? declaration
           : declaration->is(Kind::NamespaceImport) ? declaration->parent
                                                    : declaration->parent->parent;
}

}  // namespace

void Checker::reportUnusedDeclaration(Node* declaration)
{
    Node* const name = getNameOfDeclaration(declaration);
    reportUnused(declaration, name ? name : declaration, UnusedKind::Local,
                 isTypeDeclaration(declaration)
                     ? Diagnostics::_0_is_declared_but_never_used
                     : Diagnostics::_0_is_declared_but_its_value_is_never_read,
                 {name ? declarationNameToString(name) : symbolName(declaration->symbol)});
}

bool Checker::isUnreferencedLocal(Symbol* local)
{
    // A type parameter is reported by checkUnusedTypeParameters, but a variable may have its name.
    if (local->flags & SymbolFlags::TypeParameter)
        return (local->flags & SymbolFlags::Variable) &&
               !symbolReferenced(local, SymbolFlags::Variable);
    return !local->exportSymbol && !(local->flags & SymbolFlags::ModuleExports) && !symbolReferenced(local, SymbolFlags::All);
}

void Checker::checkUnusedLocalsAndParameters(Node* nodeWithLocals)
{
    if (!nodeWithLocals->locals)
        return;
    // A list of variables, a parameter and an import clause are reported as a whole when all of it is unused.
    PoolVector<Node*> variableParents, importClauses;
    const auto add = [](PoolVector<Node*>& list, Node* node) {
        if (std::find(list.begin(), list.end(), node) == list.end())
            list.push_back(node);
    };
    for (const auto& entry : *nodeWithLocals->locals) {
        Symbol* const local = entry.second;
        if (!isUnreferencedLocal(local))
            continue;
        for (Node* declaration : local->declarations) {
            switch (declaration->kind) {
                case Kind::VariableDeclaration:
                case Kind::BindingElement:
                case Kind::Parameter: {
                    Node* const root = getRootDeclaration(declaration);
                    add(variableParents, root->is(Kind::Parameter) ? root : root->parent);
                    break;
                }
                case Kind::ImportClause:
                case Kind::ImportSpecifier:
                case Kind::NamespaceImport:
                    if (!isIdentifierThatStartsWithUnderscore(declaration->name))
                        add(importClauses, importClauseFromImported(declaration));
                    break;
                case Kind::TypeParameter: break;
                default:
                    if (!isAmbientModule(declaration))
                        reportUnusedDeclaration(declaration);
                    break;
            }
        }
    }
    // A second parameter of the same name has a symbol that is in no table: it is unused when the first one is.
    if (isFunctionLike(nodeWithLocals)) {
        const std::function<bool(const Node*)> repeatsUnusedName = [&](const Node* name) {
            if (isBindingPattern(name))
                return std::any_of(name->list.begin(), name->list.end(),
                                   [&](const Node* element) { return element->name && repeatsUnusedName(element->name); });
            Symbol* const first = nodeWithLocals->locals->get(name->text);
            return first && first != name->parent->symbol && isUnreferencedLocal(first);
        };
        for (Node* parameter : nodeWithLocals->list)
            if (repeatsUnusedName(parameter->name))
                add(variableParents, parameter);
    }
    for (Node* parent : variableParents) {
        if (parent->is(Kind::Parameter)) {
            if (isParameterPropertyDeclaration(parent, parent->parent) ||
                parameterIsThisKeyword(parent))
                continue;
            if (!isIdentifierThatStartsWithUnderscore(parent->name) &&
                isUnreferencedVariableDeclaration(parent))
                reportUnusedVariable(parent, UnusedKind::Parameter);
            else if (isBindingPattern(parent->name))
                reportUnusedVariablesInPattern(parent->name, UnusedKind::Parameter);
        } else if (parent->is(Kind::VariableDeclarationList)) {
            checkUnusedVariableDeclarationList(parent);
        }
    }
    for (Node* importClause : importClauses)
        checkUnusedImports(importClause);
}

void Checker::checkUnusedVariableDeclarationList(Node* list)
{
    std::size_t unused = 0;
    for (Node* declaration : list->list)
        unused += isUnreferencedVariableDeclaration(declaration);
    if (unused > 1 && unused == list->list.size()) {
        Node* const statement = list->parent->is(Kind::VariableStatement) ? list->parent : list;
        reportUnused(list, statement, UnusedKind::Local, Diagnostics::All_variables_are_unused, {});
        return;
    }
    for (Node* declaration : list->list) {
        if (isBindingPattern(declaration->name))
            reportUnusedVariablesInPattern(declaration->name, UnusedKind::Local);
        else if (isUnreferencedVariableDeclaration(declaration))
            reportUnusedVariable(declaration, UnusedKind::Local);
    }
}

/// True when nothing that a variable, a parameter or an element of a pattern declares is used.
bool Checker::isUnreferencedVariableDeclaration(Node* node)
{
    if (node->is(Kind::OmittedExpression))
        return true;
    if (isBindingPattern(node->name)) {
        for (Node* element : node->name->list)
            if (!isUnreferencedVariableDeclaration(element))
                return false;
        return true;
    }
    if (isIdentifierThatStartsWithUnderscore(node->name)) {
        // "{ a: _a }", "[_a]", "for (const _a of b)" and "using _a = b" say that the name is not needed.
        if (node->is(Kind::BindingElement) &&
            (node->expression || node->parent->is(Kind::ArrayBindingPattern)))
            return false;
        if (node->is(Kind::VariableDeclaration)) {
            const std::uint32_t blockScopeKind =
                getCombinedNodeFlags(node) & NodeFlags::BlockScoped;
            if (isForInOrOfStatement(node->parent->parent) || blockScopeKind == NodeFlags::Using ||
                blockScopeKind == NodeFlags::AwaitUsing)
                return false;
        }
    }
    // "{ a, ...rest }": "a" is used to take it out of "rest".
    if (node->is(Kind::BindingElement) && node->parent->is(Kind::ObjectBindingPattern) &&
        node->parent->list.back() != node && node->parent->list.back()->token)
        return false;
    Symbol* const symbol =
        node->ext && node->ext->localSymbol ? node->ext->localSymbol : node->symbol;
    return !symbol || isUnreferencedLocal(symbol);
}

void Checker::reportUnusedVariable(Node* node, UnusedKind kind)
{
    if (isBindingPattern(node->name))
        reportUnusedVariablesInPattern(node->name, kind);
    else
        reportUnused(node, node->name, kind,
                     Diagnostics::_0_is_declared_but_its_value_is_never_read, {node->name->text});
}

void Checker::reportUnusedVariablesInPattern(Node* pattern, UnusedKind kind)
{
    PoolVector<Node*> unused;
    for (Node* element : pattern->list)
        if (isUnreferencedVariableDeclaration(element))
            unused.push_back(element);
    if (unused.size() > 1 && unused.size() == pattern->list.size()) {
        reportUnused(pattern, pattern, kind, Diagnostics::All_destructured_elements_are_unused, {});
        return;
    }
    for (Node* element : pattern->list) {
        if (element->is(Kind::OmittedExpression))
            continue;
        if (isBindingPattern(element->name))
            reportUnusedVariablesInPattern(element->name, kind);
        else if (std::find(unused.begin(), unused.end(), element) != unused.end())
            reportUnusedVariable(element, kind);
    }
}

void Checker::checkUnusedImports(Node* importClause)
{
    PoolVector<Node*> imported;
    if (importClause->name)
        imported.push_back(importClause);
    if (Node* const bindings = importClause->body) {
        if (bindings->is(Kind::NamespaceImport))
            imported.push_back(bindings);
        else
            imported.insert(imported.end(), bindings->list.begin(), bindings->list.end());
    }
    PoolVector<Node*> unused;
    const SymbolTable& locals = *getSourceFileOfNode(importClause)->node->locals;
    for (Node* declaration : imported)
        // (A second import of the same name is in no table.)
        if (declaration->symbol && !isIdentifierThatStartsWithUnderscore(declaration->name) &&
            locals.get(declaration->name->text) == declaration->symbol && isUnreferencedLocal(declaration->symbol))
            unused.push_back(declaration);
    if (unused.size() > 1 && unused.size() == imported.size()) {
        reportUnused(importClause, importClause->parent, UnusedKind::Local,
                     Diagnostics::All_imports_in_import_declaration_are_unused, {});
        return;
    }
    for (Node* declaration : unused)
        reportUnusedDeclaration(declaration);
}

/// "({ a: string }) => void" in a type names the parameter's property "string": most often "{ a: string }" was meant as a type.
void Checker::checkUnusedRenamedBindingElements()
{
    for (Node* node : potentialUnusedRenamedBindingElementsInTypes) {
        if (symbolReferenced(getSymbolOfDeclaration(node), SymbolFlags::All))
            continue;
        const std::string propertyName = declarationNameToString(node->expression);
        Diagnostic diagnostic = createDiagnosticForNode(
            node->name,
            Diagnostics::
                _0_is_an_unused_renaming_of_1_Did_you_intend_to_use_it_as_a_type_annotation,
            {declarationNameToString(node->name), propertyName});
        const Node* wrappingDeclaration = walkUpBindingElementsAndPatterns(node);
        if (!wrappingDeclaration->type)
            // The entire parameter needs the type.
            addRelatedInfo(
                &diagnostic,
                createFileDiagnostic(
                    getSourceFileOfNode(wrappingDeclaration), wrappingDeclaration->end, 0,
                    Diagnostics::
                        We_can_only_write_a_type_for_0_by_adding_a_type_for_the_entire_parameter_here,
                    {propertyName}));
        addDiagnostic(std::move(diagnostic));
    }
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
