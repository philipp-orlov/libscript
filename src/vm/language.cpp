// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// JavaScript's registration on the vm core: the shared ECMAScript parser, the bytecode compiler, and the VM that runs the
// result in the global scope.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <optional>

#include "script/internal/ecmascript/parser.hpp"
#include "script/internal/ecmascript/function_texts.hpp"
#include "script/internal/ecmascript/skim_ahead.hpp"
#include "script/config.hpp"
#include "script/parsed_module.hpp"
#if SCRIPT_LANG_TYPESCRIPT
#include "script/internal/ecmascript/erase.hpp"
#include "script/internal/tsc/erase.hpp"
#include "script/internal/tsc/single.hpp"
#include "script/internal/context.hpp"
#endif
#include "../vm/builtins_util.hpp"
#include "script/internal/stack_guard.hpp"
#include "script/internal/vm/compiler.hpp"
#include "script/internal/vm/convert.hpp"
#include "script/internal/vm/host.hpp"
#include "script/internal/vm/image.hpp"
#include "script/internal/vm/operators.hpp"
#include "script/internal/vm/vm.hpp"

namespace script {
namespace internal {
namespace vm {

std::shared_ptr<CompiledUnit> compileParsedModule(ContextImpl& ctx, ParsedModule& module, ModuleInfo& info);

VmProgram::~VmProgram()
{
    if (!vm || alive.expired())
        return;
    vm->removeCodeRoot(&code);
    if (code)
        vm->releaseCode(code);
}

bool VmProgram::writeImage(std::vector<std::uint8_t>& out) const
{
    return supportsImage && code && vm::writeImage(*vm, *code, out);
}

std::shared_ptr<VmProgram> VmProgram::make(ContextImpl& ctx, VM& vm, Language lang, std::string_view unitName,
                                           CodeBlock* block, bool withImage)
{
    auto unit = std::allocate_shared<VmProgram>(PoolAlloc<VmProgram>());
    unit->language = lang;
    unit->name = std::string(unitName);
    unit->context = &ctx;
    unit->alive = ctx.alive;
    unit->vm = &vm;
    unit->code = block;
    unit->supportsImage = withImage;
    vm.addCodeRoot(&unit->code);
    return unit;
}

namespace {

#if defined(SCRIPT_JIT_ENV_OVERRIDE)
/// SCRIPT_VM_IMAGE=1: every program that has an image runs from it (written and read back at once), so the test suites
/// and the fuzzers run through `writeImage` and `readImage`.
void throughImage(VM& vm, CodeBlock*& code, std::string_view name)
{
    const char* on = std::getenv("SCRIPT_VM_IMAGE");
    if (!on || *on != '1' || !code->source)
        return;
    auto image = std::make_shared<std::vector<std::uint8_t>>();
    if (!writeImage(vm, *code, *image))
        return;
    // Read as a host that keeps its bytes would read it: each function at its first call.
    vm.imageBytes.push_back(image);
    CodeBlock* read = readImage(vm, image->data(), image->size(), name, code->source, /*lazy=*/true);
    if (!read)
        throw Error(ErrorCode::InvalidOperation, "SCRIPT_VM_IMAGE: an image that was just written does not read back");
    vm.releaseCode(code);
    code = read;
}
#endif

std::shared_ptr<CompiledUnit> compileJavaScript(ContextImpl& ctx, std::string_view source, std::string_view name,
                                                std::vector<Diagnostic>&)
{
    VM& vm = ctx.vm();
    FunctionNotes notes(source);
    ecmascript::TreeMemory memory(notes.names());
    memory.large(source.size() >= kLargeSourceBytes);
    ecmascript::Parser parser(source, std::string(name), /*typescript=*/false);
    parser.useNumberRuns();
    notes.watch(parser);
    ecmascript::NodePtr tree = parser.parseProgram();
    if (ctx.diagnosing) {
        CodeBlock* code = compileProgram(
            vm, *tree, name,
            std::allocate_shared<const std::string_view>(PoolAlloc<std::string_view>(), source),
            /*lazy=*/true, false, false, notes.functions());
        vm.releaseCode(code);
        return nullptr;
    }
    CodeBlock* code = compileProgram(vm, *tree, name, ownSource(source), /*lazy=*/true, false, false, notes.functions());
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    throughImage(vm, code, name);
    if (std::getenv("SCRIPT_VM_DUMP"))
        std::fputs(dump(*code).c_str(), stderr);
#endif
    return VmProgram::make(ctx, vm, Language::JavaScript, name, code, /*withImage=*/true);
}

/// The tree of a module, which takes no context.
struct ModuleTree
{
    std::optional<FunctionNotes> notes;
    std::optional<ecmascript::TreeMemory> memory;
    ecmascript::ModuleSyntax syntax;
    ecmascript::NodePtr tree;

    ModuleTree(const std::shared_ptr<const std::string_view>& text, std::string_view name, const std::vector<std::string>& scriptParams, const ModuleInfo& info, bool typescript,
               bool lazy)
    {
        const std::string_view source = *text;
        // (`replaceInTree` and an image of the whole text want the whole tree.)
        if (lazy && !typescript && !info.replace)
            notes.emplace(source, 0);  // (most of what a program imports is not called, whatever its size)
        memory.emplace(notes ? notes->names() : nullptr);
        memory->large(source.size() >= kLargeSourceBytes);
        memory->small();
        ecmascript::Parser parser(source, std::string(name), typescript);
        if (!typescript)
            parser.useNumberRuns();
        internal::Vec<String> params;
        for (const std::string& p : scriptParams)
            params.push_back(fromUtf8(p));
        if (info.twoStep)
            parser.twoStepModule();
        if (info.jsx)
            parser.readJsx();
        if (notes && notes->functions()) {
            notes->watch(parser);
            notes->functions()->ahead = ecmascript::SkimAhead::start(text, notes->functions()->least, /*checkRegExps=*/true);
        }
        tree = parser.parseModule(syntax, params);
        if (notes && notes->functions() && notes->functions()->ahead)
            notes->functions()->ahead->end();
    }
};

/// `Context::compileModule` for both languages: the module made into one function (`ecmascript::Parser::parseModule`).
std::shared_ptr<CompiledUnit> compileModuleTree(ContextImpl& ctx, ModuleTree& module, std::shared_ptr<const std::string_view> text,
                                                std::string_view name, ModuleInfo& info, bool typescript, bool lazy)
{
    const ContextImpl::Staying staying(ctx);
    VM& vm = ctx.vm();
    const std::string_view source = *text;
    ecmascript::NodePtr& tree = module.tree;
    const ecmascript::ModuleSyntax& syntax = module.syntax;
#if SCRIPT_LANG_TYPESCRIPT
    if (typescript)
        ecmascript::erase(*tree);
#endif
    // (A function compiled later is parsed from the source again, which has none of the replacements.)
    if (info.replace && ecmascript::replaceInTree(tree, syntax, source, *info.replace))
        lazy = false;
    for (const ecmascript::ModuleSyntax::Request& r : syntax.requests)
        info.requests.push_back(ModuleInfo::Request{toUtf8(r.specifier), toUtf8(r.type), toUtf8(r.phase)});
    for (const ecmascript::ModuleSyntax::Import& i : syntax.imports)
        info.imports.push_back(ModuleInfo::Import{i.request, toUtf8(i.imported)});
    for (const ecmascript::ModuleSyntax::LocalExport& e : syntax.locals)
        info.exports.push_back(ModuleInfo::Export{toUtf8(e.exported), ModuleInfo::kLocal, std::string(), e.fixed});
    for (const ecmascript::ModuleSyntax::IndirectExport& e : syntax.indirect)
        info.exports.push_back(ModuleInfo::Export{toUtf8(e.exported), e.request, toUtf8(e.imported), false});
    info.starExports.assign(syntax.stars.begin(), syntax.stars.end());
    info.isModule = syntax.hasModuleSyntax;
    info.isAsync = syntax.topLevelAwait;
    CodeBlock* code = compileProgram(vm, *tree, name, std::move(text), lazy, typescript, info.hostScope,
                                     module.notes ? module.notes->functions() : nullptr);
#if defined(SCRIPT_JIT_ENV_OVERRIDE)
    throughImage(vm, code, name);
#endif
    return VmProgram::make(ctx, vm, typescript ? Language::TypeScript : Language::JavaScript, name, code, /*withImage=*/true);
}

std::shared_ptr<CompiledUnit> compileModuleIn(ContextImpl& ctx, std::string_view source, std::string_view name,
                                              const std::vector<std::string>& scriptParams, ModuleInfo& info, bool typescript,
                                              bool lazy)
{
    const std::shared_ptr<const std::string_view> text = ownSource(source);
    ModuleTree module(text, name, scriptParams, info, typescript, lazy);
    return compileModuleTree(ctx, module, text, name, info, typescript, lazy);
}

std::shared_ptr<CompiledUnit> compileJavaScriptModule(ContextImpl& ctx, std::string_view source, std::string_view name,
                                                      const std::vector<std::string>& scriptParams, ModuleInfo& info, bool lazy)
{
    return compileModuleIn(ctx, source, name, scriptParams, info, false, lazy);
}

/// The texts that code of `n` outside functions calls `require` with.
void requiredTexts(const ecmascript::Node& n, std::vector<std::string>& out)
{
    checkNativeStack();
    using ecmascript::NK;
    if (n.kind == NK::FunctionExpr || n.kind == NK::FunctionDecl || n.kind == NK::ArrowExpr)
        return;
    if (n.kind == NK::Call && n.a && n.a->kind == NK::Identifier && n.a->text == u"require" && n.list.size() == 1 && n.list[0]->kind == NK::StringLit)
        out.push_back(toUtf8(n.list[0]->text));
    for (const ecmascript::NodePtr* child : {&n.a, &n.b, &n.c, &n.d})
        if (*child)
            requiredTexts(**child, out);
    for (const ecmascript::NodePtr& child : n.list)
        if (child)
            requiredTexts(*child, out);
}

#if SCRIPT_LANG_TYPESCRIPT
/// The TypeScript declarations of the host classes the context has, for the checker.
[[maybe_unused]] std::string hostDeclarationsOf(const ContextImpl& ctx)
{
    std::string out;
    for (const auto& owned : ctx.hostClasses) {
        const HostClassInfo& info = *owned;
        auto params = [](const HostMember& m) {
            std::string list;
            for (std::size_t i = 0; i < m.typescriptParams.size(); ++i)
                list += (i ? ", a" : "a") + std::to_string(i) + ": " + m.typescriptParams[i];
            return list;
        };
        if (info.typeKey) {
            out += "declare class " + info.name + " {\n";
            for (const HostClassInfo::Member& member : info.members) {
                const HostMember& m = member.spec;
                const char* stat = m.isStatic ? "static " : "";
                switch (m.kind) {
                    case HostMember::Constructor:
                        out += "  constructor(" + params(m) + ");\n";
                        break;
                    case HostMember::Method:
                        out += std::string("  ") + stat + m.name + "(" + params(m) + "): " +
                               m.typescriptReturn + ";\n";
                        break;
                    case HostMember::Property:
                        out += std::string("  ") + stat + (member.setter ? "" : "readonly ") +
                               m.name + ": " + m.typescriptReturn + ";\n";
                        break;
                    case HostMember::Constant:
                        out += "  static readonly " + m.name + ": " + m.typescriptReturn + ";\n";
                        break;
                }
            }
            out += "}\n";
        } else {
            out += "declare const " + info.name + ": {\n";
            for (const HostClassInfo::Member& member : info.members) {
                const HostMember& m = member.spec;
                if (m.kind == HostMember::Method)
                    out += "  " + m.name + "(" + params(m) + "): " + m.typescriptReturn + ";\n";
                else
                    out += "  readonly " + m.name + ": " + m.typescriptReturn + ";\n";
            }
            out += "};\n";
        }
    }
    return out;
}

/// `compile(source)`, for TypeScript. The parser knows the common type syntax: a source with other type syntax, or with the old
/// decorators, goes without its types.
template <class F>
auto withKnownTypes(std::string_view source, std::string_view name, F compile) -> decltype(compile(source))
{
#if SCRIPT_TYPECHECK
    std::optional<std::string> plain;
    if (tsc::legacyDecorators(source) && (plain = tsc::eraseTypes(source, name)))
        return compile(std::string_view(*plain));
    try {
        return compile(source);
    } catch (const Error& e) {
        if (e.code() != ErrorCode::SyntaxError || !(plain = tsc::eraseTypes(source, name)))
            throw;
    }
    return compile(std::string_view(*plain));
#else
    (void)name;
    return compile(source);
#endif
}

std::shared_ptr<CompiledUnit> compileTypeScriptModule(ContextImpl& ctx, std::string_view source, std::string_view name,
                                                      const std::vector<std::string>& scriptParams, ModuleInfo& info, bool lazy)
{
    const ModuleInfo asked = info;
    return withKnownTypes(source, name, [&](std::string_view text) {
        info = asked;
        return compileModuleIn(ctx, text, name, scriptParams, info, true, lazy);
    });
}
#endif

/// `Context::loadImage`: the program of an image `Assembly::serialize` wrote, with no parse and no compile.
std::shared_ptr<CompiledUnit> loadJavaScriptImage(ContextImpl& ctx, const void* data, std::size_t bytes, std::string_view source,
                                                  std::string_view name, bool bytesStay)
{
    VM& vm = ctx.vm();
    // A host that keeps the image keeps the source with it: no copy.
    CodeBlock* code = readImage(vm, static_cast<const std::uint8_t*>(data), bytes, name,
                                bytesStay ? std::allocate_shared<const std::string_view>(PoolAlloc<std::string_view>(), source)
                                          : ownSource(source),
                                bytesStay);
    if (!code)
        return nullptr;
    return VmProgram::make(ctx, vm, Language::JavaScript, name, code, /*withImage=*/true);
}

Value runProgram(ContextImpl& ctx, CompiledUnit& unit, const std::vector<Value>&)
{
    VM& vm = ctx.vm();
    auto& program = static_cast<VmProgram&>(unit);
    if (!program.code)
        throw Error(ErrorCode::InvalidOperation, "the program's context has ended");
    ContextImpl::ActiveEngine active(ctx, EngineKind::Vm);
    host::syncHostClasses(ctx);
    if (!(program.code->flags & CodeBlock::kRealmKnown))
        program.code->flags |= CodeBlock::kRealmKnown | vm.realmBits;
    else if ((program.code->flags ^ vm.realmBits) & JSFunction::kRealmMask)
        throw Error(ErrorCode::InvalidOperation, "the program has run in another realm: compile it for each realm it runs in");
    JSFunction* main = vm.newFunction(vm.protos.function, program.code, nullptr, 0);
    Handle keep = Handle::adopt(toJSValue(main));
    JSValue result = vm.call(keep.get(), toJSValue(vm.global), nullptr, 0);
    if (result.isException())
        host::raisePending(vm);
    Value out = toValue(vm, result);
    release(result);
    return out;
}

}  // namespace

/// While the script `source` is parsed and compiled: the functions that scripts before it had, when it is large enough to
/// have functions left to compile.
struct ScriptTexts
{
    ecmascript::FunctionTexts* texts = nullptr;
    ScriptTexts(VM& vm, std::string_view source)
    {
        if (source.size() < ecmascript::FunctionTexts::kProgramBytes)
            return;
        if (!vm.functionTexts)
            vm.functionTexts = std::make_shared<ecmascript::FunctionTexts>();
        texts = vm.functionTexts.get();
        texts->begin(source.size());
        texts->enter();
    }
    ~ScriptTexts()
    {
        if (texts)
            texts->leave();
    }
    ScriptTexts(const ScriptTexts&) = delete;
    ScriptTexts& operator=(const ScriptTexts&) = delete;
};

CodeBlock* VM::keptText(std::string_view text, std::uint64_t sort, std::size_t* place)
{
    constexpr std::size_t kMostKept = 65536;
    *place = kNotKept;
    if (text.size() > kMostKept || text.find('`') != std::string_view::npos)
        return nullptr;
    const std::size_t hash = std::hash<std::string_view>()(text);
    const auto known = std::find_if(keptFunctions.begin(), keptFunctions.end(), [&](const KeptFunction& k) {
        return k.hash == hash && k.sort == sort && k.realmBits == realmBits && (!k.code || k.text == text);
    });
    *place = std::size_t(known - keptFunctions.begin());
    if (known == keptFunctions.end())
        return nullptr;
    known->idle = 0;
    return known->code;
}

void VM::keepText(std::string_view text, std::uint64_t sort, std::size_t place, CodeBlock* code)
{
    if (place == kNotKept)
        return;
    const std::size_t hash = std::hash<std::string_view>()(text);
    if (place < keptFunctions.size()) {
        if (keptFunctions[place].hash != hash || keptFunctions[place].code)
            return;  // (a collection while it was compiled moved them)
        keptFunctions[place].text = text;
        keptFunctions[place].code = code;
        ++code->refs;
        return;
    }
    KeptFunction k{hash, sort, realmBits, 0, nullptr, {}};
    if (keptFunctions.size() < kKeptFunctions) {
        keptFunctions.push_back(std::move(k));
    } else {
        KeptFunction& old = keptFunctions[keptNext++ % kKeptFunctions];
        if (old.code)
            releaseCode(old.code);
        old = std::move(k);
    }
}

JSValue VM::evalSource(std::string_view source, std::string_view name)
{
    CodeBlock* code = nullptr;
    try {
        const ScriptTexts known(*this, source);
        FunctionNotes notes(source, ecmascript::FunctionTexts::kProgramBytes);
        ecmascript::TreeMemory memory(notes.names());
        ecmascript::Parser parser(source, std::string(name), /*typescript=*/false);
        parser.useNumberRuns();
        parser.useTexts(known.texts);
        notes.watch(parser);
        ecmascript::NodePtr tree = parser.parseProgram();
        const std::shared_ptr<const std::string_view> own = ownSource(source);
        code = compileProgram(*this, *tree, name, own, /*lazy=*/true, false, false, notes.functions());
        if (known.texts)
            known.texts->keep(own, notes.functions());
    } catch (const Error& e) {
        return throwError(e.code() == ErrorCode::CompileError ? ErrorCode::SyntaxError : e.code(), e.what());
    } catch (const std::bad_alloc&) {
        return throwError(ErrorCode::RangeError, "the source is too large to compile");  // (the pool of the parser is full)
    }
    JSFunction* main = newFunction(protos.function, code, nullptr, 0);
    releaseCode(code);  // the function has its own count
    Handle keep = Handle::adopt(toJSValue(main));
    return call(keep.get(), toJSValue(global), nullptr, 0);
}

JSValue VM::functionFromSource(std::string_view text, std::string_view emptyBody)
{
    // The one statement of the program, when it is a function expression and nothing else.
    const auto functionOf = [](ecmascript::Node& tree) -> ecmascript::Node* {
        if (tree.list.size() != 1 || tree.list[0]->kind != ecmascript::NK::ExprStatement)
            return nullptr;
        ecmascript::Node* fn = tree.list[0]->a.get();
        return fn && fn->kind == ecmascript::NK::FunctionExpr ? fn : nullptr;
    };
    const auto run = [this](CodeBlock* code) {
        JSFunction* main = newFunction(protos.function, code, nullptr, 0);
        Handle keep = Handle::adopt(toJSValue(main));
        return call(keep.get(), toJSValue(global), nullptr, 0);
    };
    std::size_t place;
    if (CodeBlock* const kept = keptText(text, emptyBody.size(), &place))
        return run(kept);
    CodeBlock* code = nullptr;
    try {
        ecmascript::TreeMemory memory;
        if (!emptyBody.empty()) {
            // The parameters with an empty body: when this is one function with nothing in it, the parameters end where
            // the text says, and the parser comes to the body of `text` in the same state.
            ecmascript::Parser parser(emptyBody, "<function>", /*typescript=*/false);
            ecmascript::NodePtr tree = parser.parseProgram();
            const ecmascript::Node* fn = functionOf(*tree);
            if (!fn || !fn->d || !fn->d->list.empty())
                return throwError(ErrorCode::SyntaxError, "the parameters of the function are not a parameter list");
        }
        ecmascript::Parser parser(text, "<function>", /*typescript=*/false);
        ecmascript::NodePtr tree = parser.parseProgram();
        ecmascript::Node* fn = functionOf(*tree);
        if (!fn)
            return throwError(ErrorCode::SyntaxError, "the body of the function is not a function body");
        fn->namedExpr = false;  // no binding of `anonymous` inside
        code = compileProgram(*this, *tree, "<function>", ownSource(text), /*lazy=*/true);
        keepText(text, emptyBody.size(), place, code);
    } catch (const Error& e) {
        return throwError(e.code() == ErrorCode::CompileError ? ErrorCode::SyntaxError : e.code(), e.what());
    } catch (const std::bad_alloc&) {
        return throwError(ErrorCode::RangeError, "the source is too large to compile");  // (the pool of the parser is full)
    }
    const JSValue made = run(code);
    releaseCode(code);  // the function has its own count
    return made;
}

JSValue VM::evalIndirect(std::string_view source, bool* compiled)
{
    std::size_t place;
    CodeBlock* code = keptText(source, kEvalText, &place);
    if (code)
        ++code->refs;
    else try {
        const ScriptTexts known(*this, source);
        FunctionNotes notes(source, ecmascript::FunctionTexts::kProgramBytes);
        ecmascript::TreeMemory memory(notes.names());
        ecmascript::Parser parser(source, "<eval>", /*typescript=*/false);
        parser.useTexts(known.texts);
        notes.watch(parser);
        ecmascript::NodePtr tree = parser.parseProgram();
        const std::shared_ptr<const std::string_view> own = ownSource(source);
        code = compileEval(*this, *tree, "<eval>", own, {}, false, 0, {}, {}, {}, /*lazy=*/true, {}, notes.functions());
        if (known.texts)
            known.texts->keep(own, notes.functions());
        keepText(source, kEvalText, place, code);
    } catch (const Error& e) {
        return throwError(e.code() == ErrorCode::CompileError ? ErrorCode::SyntaxError : e.code(), e.what());
    } catch (const std::bad_alloc&) {
        return throwError(ErrorCode::RangeError, "the source is too large to compile");  // (the pool of the parser is full)
    }
    if (compiled)
        *compiled = true;
    JSFunction* f = newFunction(protos.function, code, nullptr, 0);
    releaseCode(code);  // the function has its own count
    Handle keep = Handle::adopt(toJSValue(f));
    return call(keep.get(), JSValue::undefined(), nullptr, 0);
}

JSValue VM::evalDirect(JSValue sourceValue)
{
    Frame* fr = frameTop - 1;
    const CodeBlock* caller = fr->code;
    const Vec<EvalVar>& vars = caller->evalScopes[evalIndex];
    const std::string text = toUtf8(asString(sourceValue)->text());
    // (One text at one place in the code: what the names mean there is the same each time.)
    const std::uint64_t site = kEvalText + 1 + (caller->uid << 20) + evalIndex;
    std::size_t place = kNotKept;
    CodeBlock* code = evalIndex >> 20 ? nullptr : keptText(text, site, &place);
    if (code)
        ++code->refs;
    else try {
        Vec<String> names;
        Vec<std::uint16_t> depths;
        Vec<String> params;
        Vec<std::uint8_t> flags;
        Vec<EvalMapped> mapped;
        for (const EvalVar& v : vars) {
            names.push_back(String(asStringCell(caller->atoms[v.atom])->text()));
            depths.push_back(v.depth);
            if (v.param)
                params.push_back(names.back());
            flags.push_back(v.flags);
            if (v.mapIndex >= 0) {
                mapped.resize(names.size());
                mapped.back() = {v.mapIndex, String(asStringCell(caller->atoms[v.margs])->text())};
            }
        }
        ecmascript::TreeMemory memory;
        ecmascript::Parser parser(text, "<eval>", /*typescript=*/false);
        ecmascript::NodePtr tree = parser.parseProgram();
        code = compileEval(*this, *tree, "<eval>", ownSource(text), names,
                           (caller->flags & CodeBlock::kStrict) != 0, evalIndex < caller->evalHome.size() ? caller->evalHome[evalIndex] : std::uint8_t(0),
                           depths, params, flags, /*lazy=*/false, mapped);
        keepText(text, site, place, code);
    } catch (const Error& e) {
        return throwError(e.code() == ErrorCode::CompileError ? ErrorCode::SyntaxError : e.code(), e.what());
    } catch (const std::bad_alloc&) {
        return throwError(ErrorCode::RangeError, "the source is too large to compile");  // (the pool of the parser is full)
    }
    const std::uint32_t n = std::uint32_t(code->upvals.size());
    std::vector<Box*> boxes(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        const EvalVar& v = vars[code->upvals[i].index];
        boxes[i] = v.local ? reinterpret_cast<Box*>(fr->R[v.index].asCell()) : fr->fn->upvals()[v.index];
    }
    JSFunction* f = newFunction(protos.function, code, boxes.data(), n);
    releaseCode(code);  // the function has its own count
    Handle keep = Handle::adopt(toJSValue(f));
    // `super.x` in the eval code looks up from the caller's home object, as an arrow there would.
    if (const Rare* home = fr->fn->rare(); home && isObject(home->home)) {
        retain(home->home);
        f->leafRareOf(*this).home = home->home;
    }
    return call(keep.get(), JSValue::undefined(), nullptr, 0);
}

#if SCRIPT_LANG_TYPESCRIPT
namespace {

/// What the embedder installed on the global object is visible to a script, so the checker has to know it is there.
[[maybe_unused]] std::vector<std::string> hostGlobals(VM& vm)
{
    Vec<Handle> keys;
    bi::ownKeys(vm, vm.global, true, false, false, keys);
    std::vector<std::string> names;
    for (const Handle& k : keys)
        if (isString(k.get()))
            names.push_back(toUtf8(asString(k.get())->text()));
    return names;
}

std::shared_ptr<CompiledUnit> compileTypeScript(ContextImpl& ctx, std::string_view source, std::string_view name,
                                                [[maybe_unused]] std::vector<Diagnostic>& diagnostics)
{
    VM& vm = ctx.vm();
    host::syncHostClasses(ctx);
    return withKnownTypes(source, name, [&](std::string_view text) -> std::shared_ptr<CompiledUnit> {
        ecmascript::TreeMemory memory;
        ecmascript::Parser parser(text, std::string(name), /*typescript=*/true);
        ecmascript::NodePtr tree = parser.parseProgram();
        if (ctx.options.check.enabled) {
#if SCRIPT_TYPECHECK
            if (!tsc::checkSingleSource(source, name, ctx.options.check, hostGlobals(vm), hostDeclarationsOf(ctx) + vm.ambient, diagnostics))
                return nullptr;
#else
            throw Error(ErrorCode::NotSupported, "TypeScript type checking requires SCRIPT_TYPECHECK=ON");
#endif
        }
        ecmascript::erase(*tree);
        if (ctx.diagnosing) {
            CodeBlock* code = compileProgram(
                vm, *tree, name, std::allocate_shared<const std::string_view>(PoolAlloc<std::string_view>(), text));
            vm.releaseCode(code);
            return nullptr;
        }
        return VmProgram::make(ctx, vm, Language::TypeScript, name, compileProgram(vm, *tree, name, ownSource(text)),
                               /*withImage=*/true);
    });
}

void declareTypeScript(ContextImpl& ctx, std::string_view declarations)
{
    // Parsed here so a malformed declaration is reported where it was added.
    withKnownTypes(declarations, "<declare>.d.ts", [](std::string_view text) {
        ecmascript::TreeMemory memory;
        ecmascript::Parser parser(text, "<declare>", /*typescript=*/true);
        parser.parseProgram();
        return true;
    });
    ctx.vm().ambient += std::string(declarations);
    ctx.vm().ambient += '\n';
}

}  // namespace

const LanguageInfo& typescriptLanguage() noexcept
{
    static const char* const extensions[] = {".ts", ".mts", nullptr};
    static const LanguageInfo info = [] {
        LanguageInfo l;
        l.id = Language::TypeScript;
        l.name = "typescript";
        l.extensions = extensions;
        l.engine = EngineKind::Vm;
        l.compile = &compileTypeScript;
        l.run = &runProgram;
        l.declare = &declareTypeScript;
        l.compileModule = &compileTypeScriptModule;
        return l;
    }();
    return info;
}
#endif

const LanguageInfo& javascriptLanguage() noexcept
{
    static const char* const extensions[] = {".js", ".mjs", ".cjs", nullptr};
    static const LanguageInfo info = [] {
        LanguageInfo l;
        l.id = Language::JavaScript;
        l.name = "javascript";
        l.extensions = extensions;
        l.engine = EngineKind::Vm;
        l.compile = &compileJavaScript;
        l.run = &runProgram;
        l.compileModule = &compileJavaScriptModule;
        l.compileParsed = &compileParsedModule;
        l.loadImage = &loadJavaScriptImage;
        return l;
    }();
    return info;
}

}  // namespace vm
}  // namespace internal

struct ParsedModule::State
{
    std::string name;
    std::shared_ptr<const std::string_view> source;
    std::optional<internal::vm::ModuleTree> module;  ///< none: the source has an error
};

ParsedModule::ParsedModule(std::string source, std::string name, const std::vector<std::string>& scriptParams) : state_(std::make_unique<State>())
{
    state_->name = std::move(name);
    state_->source = internal::vm::ownSource(std::move(source));
    try {
        state_->module.emplace(state_->source, state_->name, scriptParams, ModuleInfo(), /*typescript=*/false, /*lazy=*/true);
        state_->module->memory->leave();
    } catch (const Error&) {
        state_->module.reset();
    }
}

ParsedModule::~ParsedModule() = default;
ParsedModule::ParsedModule(ParsedModule&&) noexcept = default;
ParsedModule& ParsedModule::operator=(ParsedModule&&) noexcept = default;

ParsedModule::operator bool() const noexcept { return state_ && state_->module; }
std::string_view ParsedModule::source() const noexcept { return *state_->source; }

std::vector<std::string> ParsedModule::needs() const
{
    std::vector<std::string> out;
    if (!*this)
        return out;
    const internal::vm::ModuleTree& module = *state_->module;
    for (const internal::ecmascript::ModuleSyntax::Request& r : module.syntax.requests)
        if (r.type.empty() && r.phase.empty())
            out.push_back(internal::toUtf8(r.specifier));
    if (!module.syntax.hasModuleSyntax)
        internal::vm::requiredTexts(*module.tree->list[0]->a->d, out);  // (`Parser::parseModule` makes a program of one function)
    return out;
}

namespace internal {
namespace vm {

std::shared_ptr<CompiledUnit> compileParsedModule(ContextImpl& ctx, ParsedModule& module, ModuleInfo& info)
{
    // (On the newest place of this thread for as long as it is used.)
    const std::unique_ptr<ParsedModule::State> state = std::move(module.state_);
    state->module->memory->enter();
    return compileModuleTree(ctx, *state->module, state->source, state->name, info, /*typescript=*/false, /*lazy=*/true);
}

}  // namespace vm
}  // namespace internal

}  // namespace script
