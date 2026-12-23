// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0
// Members of Checker that only flow.cpp uses, but for the first group: the other parts save, change and restore these.

/// Set when a body is too large to analyze (TS2563): every reference has the error type until the end of that body.
/// checkBlock keeps the value from before a function's or module's body and puts it back after it.
bool flowAnalysisDisabled = false;
/// Counts the calls of getFlowTypeOfReference: getTypeOfExpression caches a type only when this moved.
int flowInvocationCount = 0;
/// The loops in work are the entries [flowLoopStart, flowLoopCount) of the stack. checkExpressionCached sets
/// "flowLoopStart = flowLoopCount" and "flowTypeCache = nullptr" while it runs, and puts both back.
int flowLoopStart = 0, flowLoopCount = 0;
/// Types that getTypeOfExpression found while a flow was analyzed; null: none yet.
std::shared_ptr<std::unordered_map<const Node*, Type*>> flowTypeCache;

// ---- flow.cpp only ----

/// The type at a shared flow node, in the getFlowTypeOfReference that runs: each one uses the end of the list.
struct SharedFlow
{
    FlowNode* flow;
    Type* type;
    bool incomplete;
};
std::vector<SharedFlow> sharedFlows;
/// A loop that is in work for one reference, and the types found for it so far.
struct FlowLoop
{
    FlowNode* flow;
    std::string key;
    const TypeVec* types;
};
std::vector<FlowLoop> flowLoops;
/// The finished types of loops: by flow node id, then by the key of the reference.
std::unordered_map<std::uint32_t, std::unordered_map<std::string, Type*>> flowLoopCaches;

/// By flow node id: 0 unknown, 1 true, -1 false.
PoolVector<signed char> flowNodeReachable, flowNodePostSuper;
signed char& flowNodeState(PoolVector<signed char>& states, const FlowNode* flow);
/// The last answer of isReachableFlowNode.
FlowNode* lastFlowNode = nullptr;
bool lastFlowNodeReachable = false;

/// Evolving array types by the id of their element type.
std::unordered_map<std::uint32_t, Type*> evolvingArrayTypes;
/// By the ids of the declared and the assigned type.
std::unordered_map<std::uint64_t, Type*> assignmentReducedTypes;
/// By the ids of the type and the candidate; one map for each pair of "assumeTrue" (1) and "checkDerived" (2).
std::unordered_map<std::uint64_t, Type*> narrowedTypes[4];
/// The results of getSwitchClauseTypeOfWitnesses; null: a clause is no string.
std::unordered_map<const Node*, PoolVector<Atom>*> switchClauseWitnesses;

Node* createThisPropertyReference(Symbol* symbol, Node* container);
