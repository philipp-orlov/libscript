// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// Checks a program: syntax first, then the options, then the types on several threads; and keeps the results of a check for the
// next one. The files are given to the checkers by their place in the program, so that the same program has the same errors
// in every run.
#include <algorithm>
#include <chrono>

#include "base/xxh3.hpp"
#include "script/internal/tsc/checker.hpp"
#include "script/internal/tsc/loader.hpp"
#include "script/internal/tsc/utilities.hpp"
#include "sys/fs.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

namespace fs = sys::fs;
using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// --------------------------------------------------- errors that are left out ---

/// Errors that JavaScript has without "checkJs": those of the language, not of types.
bool isPlainJSError(int code)
{
    static const std::unordered_set<int> codes = {
        Diagnostics::Cannot_redeclare_block_scoped_variable_0.code,
        Diagnostics::A_module_cannot_have_multiple_default_exports.code,
        Diagnostics::Another_export_default_is_here.code,
        Diagnostics::The_first_export_default_is_here.code,
        Diagnostics::Identifier_expected_0_is_a_reserved_word_at_the_top_level_of_a_module.code,
        Diagnostics::Identifier_expected_0_is_a_reserved_word_in_strict_mode_Modules_are_automatically_in_strict_mode.code,
        Diagnostics::Identifier_expected_0_is_a_reserved_word_that_cannot_be_used_here.code,
        Diagnostics::constructor_is_a_reserved_word.code,
        Diagnostics::delete_cannot_be_called_on_an_identifier_in_strict_mode.code,
        Diagnostics::Code_contained_in_a_class_is_evaluated_in_JavaScript_s_strict_mode_which_does_not_allow_this_use_of_0_For_more_information_see_https_Colon_Slash_Slashdeveloper_mozilla_org_Slashen_US_Slashdocs_SlashWeb_SlashJavaScript_SlashReference_SlashStrict_mode.code,
        Diagnostics::Invalid_use_of_0_Modules_are_automatically_in_strict_mode.code,
        Diagnostics::Invalid_use_of_0_in_strict_mode.code,
        Diagnostics::A_label_is_not_allowed_here.code,
        Diagnostics::with_statements_are_not_allowed_in_strict_mode.code,
        Diagnostics::A_break_statement_can_only_be_used_within_an_enclosing_iteration_or_switch_statement.code,
        Diagnostics::A_break_statement_can_only_jump_to_a_label_of_an_enclosing_statement.code,
        Diagnostics::A_class_declaration_without_the_default_modifier_must_have_a_name.code,
        Diagnostics::A_class_member_cannot_have_the_0_keyword.code,
        Diagnostics::A_comma_expression_is_not_allowed_in_a_computed_property_name.code,
        Diagnostics::A_continue_statement_can_only_be_used_within_an_enclosing_iteration_statement.code,
        Diagnostics::A_continue_statement_can_only_jump_to_a_label_of_an_enclosing_iteration_statement.code,
        Diagnostics::A_default_clause_cannot_appear_more_than_once_in_a_switch_statement.code,
        Diagnostics::A_default_export_must_be_at_the_top_level_of_a_file_or_module_declaration.code,
        Diagnostics::A_definite_assignment_assertion_is_not_permitted_in_this_context.code,
        Diagnostics::A_destructuring_declaration_must_have_an_initializer.code,
        Diagnostics::A_get_accessor_cannot_have_parameters.code,
        Diagnostics::A_rest_element_cannot_contain_a_binding_pattern.code,
        Diagnostics::A_rest_element_cannot_have_a_property_name.code,
        Diagnostics::A_rest_element_cannot_have_an_initializer.code,
        Diagnostics::A_rest_element_must_be_last_in_a_destructuring_pattern.code,
        Diagnostics::A_rest_parameter_cannot_have_an_initializer.code,
        Diagnostics::A_rest_parameter_must_be_last_in_a_parameter_list.code,
        Diagnostics::A_rest_parameter_or_binding_pattern_may_not_have_a_trailing_comma.code,
        Diagnostics::A_return_statement_cannot_be_used_inside_a_class_static_block.code,
        Diagnostics::A_set_accessor_cannot_have_rest_parameter.code,
        Diagnostics::A_set_accessor_must_have_exactly_one_parameter.code,
        Diagnostics::An_export_declaration_can_only_be_used_at_the_top_level_of_a_module.code,
        Diagnostics::An_export_declaration_cannot_have_modifiers.code,
        Diagnostics::An_import_declaration_can_only_be_used_at_the_top_level_of_a_module.code,
        Diagnostics::An_import_declaration_cannot_have_modifiers.code,
        Diagnostics::An_object_member_cannot_be_declared_optional.code,
        Diagnostics::Argument_of_dynamic_import_cannot_be_spread_element.code,
        Diagnostics::Cannot_assign_to_private_method_0_Private_methods_are_not_writable.code,
        Diagnostics::Cannot_redeclare_identifier_0_in_catch_clause.code,
        Diagnostics::Catch_clause_variable_cannot_have_an_initializer.code,
        Diagnostics::Class_decorators_can_t_be_used_with_static_private_identifier_Consider_removing_the_experimental_decorator.code,
        Diagnostics::Classes_can_only_extend_a_single_class.code,
        Diagnostics::Classes_may_not_have_a_field_named_constructor.code,
        Diagnostics::Did_you_mean_to_use_a_Colon_An_can_only_follow_a_property_name_when_the_containing_object_literal_is_part_of_a_destructuring_pattern.code,
        Diagnostics::Duplicate_label_0.code,
        Diagnostics::A_deferred_import_must_specify_a_namespace_binding.code,
        Diagnostics::A_source_phase_import_must_specify_a_local_binding.code,
        Diagnostics::Named_and_namespace_imports_are_not_allowed_in_a_source_phase_import.code,
        Diagnostics::Source_phase_imports_are_only_supported_when_the_module_option_is_set_to_esnext_nodenext_or_preserve.code,
        Diagnostics::Dynamic_imports_can_only_accept_a_module_specifier_and_an_optional_set_of_attributes_as_arguments.code,
        Diagnostics::for_await_loops_cannot_be_used_inside_a_class_static_block.code,
        Diagnostics::JSX_attributes_must_only_be_assigned_a_non_empty_expression.code,
        Diagnostics::JSX_elements_cannot_have_multiple_attributes_with_the_same_name.code,
        Diagnostics::JSX_expressions_may_not_use_the_comma_operator_Did_you_mean_to_write_an_array.code,
        Diagnostics::JSX_property_access_expressions_cannot_include_JSX_namespace_names.code,
        Diagnostics::Jump_target_cannot_cross_function_boundary.code,
        Diagnostics::Line_terminator_not_permitted_before_arrow.code,
        Diagnostics::Modifiers_cannot_appear_here.code,
        Diagnostics::Only_a_single_variable_declaration_is_allowed_in_a_for_in_statement.code,
        Diagnostics::Only_a_single_variable_declaration_is_allowed_in_a_for_of_statement.code,
        Diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies.code,
        Diagnostics::Private_identifiers_are_only_allowed_in_class_bodies_and_may_only_be_used_as_part_of_a_class_member_declaration_property_access_or_on_the_left_hand_side_of_an_in_expression.code,
        Diagnostics::Property_0_is_not_accessible_outside_class_1_because_it_has_a_private_identifier.code,
        Diagnostics::Tagged_template_expressions_are_not_permitted_in_an_optional_chain.code,
        Diagnostics::The_left_hand_side_of_a_for_of_statement_may_not_be_async.code,
        Diagnostics::The_variable_declaration_of_a_for_in_statement_cannot_have_an_initializer.code,
        Diagnostics::The_variable_declaration_of_a_for_of_statement_cannot_have_an_initializer.code,
        Diagnostics::Trailing_comma_not_allowed.code,
        Diagnostics::Variable_declaration_list_cannot_be_empty.code,
        Diagnostics::_0_and_1_operations_cannot_be_mixed_without_parentheses.code,
        Diagnostics::_0_expected.code,
        Diagnostics::_0_is_not_a_valid_meta_property_for_keyword_1_Did_you_mean_2.code,
        Diagnostics::_0_list_cannot_be_empty.code,
        Diagnostics::_0_modifier_already_seen.code,
        Diagnostics::_0_modifier_cannot_appear_on_a_constructor_declaration.code,
        Diagnostics::_0_modifier_cannot_appear_on_a_module_or_namespace_element.code,
        Diagnostics::_0_modifier_cannot_appear_on_a_parameter.code,
        Diagnostics::_0_modifier_cannot_appear_on_class_elements_of_this_kind.code,
        Diagnostics::_0_modifier_cannot_be_used_here.code,
        Diagnostics::_0_modifier_must_precede_1_modifier.code,
        Diagnostics::_0_declarations_can_only_be_declared_inside_a_block.code,
        Diagnostics::_0_declarations_must_be_initialized.code,
        Diagnostics::extends_clause_already_seen.code,
        Diagnostics::let_is_not_allowed_to_be_used_as_a_name_in_let_or_const_declarations.code,
        Diagnostics::Class_constructor_may_not_be_a_generator.code,
        Diagnostics::Class_constructor_may_not_be_an_accessor.code,
        Diagnostics::await_expressions_are_only_allowed_within_async_functions_and_at_the_top_levels_of_modules.code,
        Diagnostics::await_using_statements_are_only_allowed_within_async_functions_and_at_the_top_levels_of_modules.code,
        Diagnostics::Private_field_0_must_be_declared_in_an_enclosing_class.code,
        Diagnostics::Private_identifiers_cannot_be_used_as_parameters.code,
        Diagnostics::This_condition_will_always_return_0_since_JavaScript_compares_objects_by_reference_not_value.code,
    };
    return codes.count(code) != 0;
}

/// Takes out what "@ts-ignore" and "@ts-expect-error" above a line hide; "used" says which directives hid something.
void applyDirectives(const SourceFile& f, std::vector<Diagnostic>& errors, std::vector<bool>& used)
{
    used.assign(f.commentDirectives.size(), false);
    if (f.commentDirectives.empty())
        return;
    const auto lineOf = [&](std::uint32_t pos) {
        return std::size_t(std::upper_bound(f.lineStarts.begin(), f.lineStarts.end(), pos) - f.lineStarts.begin()) - 1;
    };
    std::unordered_map<std::size_t, std::size_t> byLine;
    for (std::size_t i = 0; i < f.commentDirectives.size(); ++i)
        byLine[lineOf(f.commentDirectives[i].pos)] = i;
    errors.erase(std::remove_if(errors.begin(), errors.end(),
                                [&](const Diagnostic& d) {
                                    if (d.file != &f)
                                        return false;
                                    for (std::size_t line = lineOf(d.start); line-- > 0;) {
                                        const auto it = byLine.find(line);
                                        if (it != byLine.end()) {
                                            used[it->second] = true;
                                            return true;
                                        }
                                        std::string_view text = f.text.substr(f.lineStarts[line], f.lineStarts[line + 1] - f.lineStarts[line]);
                                        const std::size_t first = text.find_first_not_of(" \t\r\n\v\f");
                                        if (first != std::string_view::npos && text.substr(first, 2) != "//")
                                            return false;
                                    }
                                    return false;
                                }),
                 errors.end());
}

/// The same for the parts of a file that a content mapper marks.
void applyMappedDirectives(SourceFile& f, const MappedText& text, std::vector<Diagnostic>& errors)
{
    std::vector<bool> used(text.directives.size());
    errors.erase(std::remove_if(errors.begin(), errors.end(),
                                [&](const Diagnostic& d) {
                                    bool hidden = false;
                                    for (std::size_t i = 0; i < text.directives.size(); ++i)
                                        if (d.file == &f && d.start >= text.directives[i].virtualStart && d.start < text.directives[i].virtualEnd)
                                            hidden = used[i] = true;
                                    return hidden;
                                }),
                 errors.end());
    for (std::size_t i = 0; i < text.directives.size(); ++i) {
        const MappedText::Directive& m = text.directives[i];
        if (!m.expect || used[i])
            continue;
        Diagnostic d;
        d.file = &f;
        d.start = m.originalStart;
        d.length = m.originalLength;
        d.code = m.code;
        d.messageText = m.message;
        errors.push_back(std::move(d));
    }
}

/// The errors of one file: what the binder and the checkers say ("errors"), without what the file does not want to hear.
std::vector<Diagnostic> semanticDiagnostics(const Program& program, std::vector<Diagnostic> errors, SourceFile& f)
{
    errors.insert(errors.begin(), f.bindDiagnostics.begin(), f.bindDiagnostics.end());
    sortAndDeduplicateDiagnostics(errors);
    const Program::Loader::FileInfo* info = program.loader->find(&f);
    if (isPlainJSFile(&f, program.options.checkJs)) {
        errors.erase(std::remove_if(errors.begin(), errors.end(), [](const Diagnostic& d) { return !isPlainJSError(d.code); }), errors.end());
        return errors;
    }
    std::vector<bool> used;
    applyDirectives(f, errors, used);
    for (std::size_t i = 0; i < used.size(); ++i)
        if (!used[i] && f.commentDirectives[i].expectError)
            errors.push_back(createFileDiagnostic(&f, f.commentDirectives[i].pos, f.commentDirectives[i].end - f.commentDirectives[i].pos,
                                                  Diagnostics::Unused_ts_expect_error_directive));
    if (info && info->mapped)
        applyMappedDirectives(f, *info->mapped, errors);
    return errors;
}

/// True when TypeScript's own library files cannot have an error, so that there is no need to check them: they are complete, and
/// the program adds nothing to what they declare. (No compiler option gives an error in them: tests/typescript/library_errors.py.)
bool libraryHasNoErrors(const Program& program)
{
    const auto has = [&](const std::string& name) {
        return std::any_of(program.files.begin(), program.files.end(),
                           [&](const auto& f) { return f->isDefaultLib && f->fileName == "bundled:///libs/lib." + name + ".d.ts"; });
    };
    if (!has("es5") || (has("dom") && has("webworker")))
        return false;
    constexpr std::string_view kStart = "bundled:///libs/lib.";
    PoolVector<const SymbolTable*> declared;
    for (const auto& f : program.files) {
        if (!f->isDefaultLib)
            continue;
        if (!startsWith(f->fileName, kStart))
            return false;
        // "es2021.intl" needs what "es2021" brings.
        const std::string name = f->fileName.substr(kStart.size());
        const std::string year = name.substr(0, name.find('.'));
        // (The libraries of the browser and of workers bring "es2018.asynciterable" with what it needs.)
        const bool isOfHost = name == "es2018.asynciterable.d.ts" && (has("dom") || has("webworker"));
        if (startsWith(year, "es") && !has(year) && !has("esnext") && !isOfHost)
            return false;
        if (f->node->locals)
            declared.push_back(f->node->locals);
    }
    const auto changesLibrary = [&](const SymbolTable* table) {
        return table && std::any_of(table->begin(), table->end(), [&](const auto& entry) {
                   return std::any_of(declared.begin(), declared.end(), [&](const SymbolTable* t) { return t->get(entry.first); });
               });
    };
    return std::none_of(program.files.begin(), program.files.end(), [&](const auto& f) {
        if (f->isDefaultLib)
            return false;
        return (!isExternalOrCommonJsModule(f.get()) && changesLibrary(f->node->locals)) ||
               std::any_of(f->moduleAugmentations.begin(), f->moduleAugmentations.end(), [&](const Node* name) {
                   return isGlobalScopeAugmentation(name->parent) && name->parent->symbol && changesLibrary(name->parent->symbol->exports);
               });
    });
}

// ---------------------------------------------------- the results of a check ---

std::string hex(std::uint64_t n)
{
    char out[17];
    std::snprintf(out, sizeof out, "%016llx", static_cast<unsigned long long>(n));
    return out;
}
std::uint64_t hashOf(std::string_view s) { return base::xxh3_64(s.data(), s.size()); }

/// The text of a file without what no other file can see: the bodies of functions whose type does not come from the body.
class ShapeText
{
public:
    explicit ShapeText(const SourceFile& f) : f_(f)
    {
        if (!isSourceFileJS(&f) && f.node)
            visit(f.node);
        out_.append(f.text.substr(std::min<std::size_t>(from_, f.text.size())));
    }
    const std::string& text() const noexcept { return out_; }

private:
    static bool isJsx(const Node* e)
    {
        while (e && e->is(Kind::ParenthesizedExpression))
            e = e->expression;
        return isJsxElementLike(e);
    }
    /// Each return gives a JSX element, and the function cannot end without one.
    static bool returnsJsx(const Node* n)
    {
        Node* const body = n->body;
        if (!body->is(Kind::Block))
            return isJsx(body);
        return !body->list.empty() && body->list[body->list.size() - 1]->is(Kind::ReturnStatement) &&
               !forEachReturnStatement(body, [](Node* r) { return !isJsx(r->expression); });
    }
    static bool bodyIsPrivate(const Node* n)
    {
        if (!isFunctionLike(n) || !n->body || n->is(Kind::Constructor))
            return false;
        return n->type || n->is(Kind::SetAccessor) || returnsJsx(n);
    }
    void visit(Node* n)
    {
        forEachChild(n, [&](Node* c) {
            if (n->body == c && bodyIsPrivate(n) && c->pos >= from_) {
                out_.append(f_.text.substr(from_, c->pos - from_)).append("\x01");
                from_ = c->end;
                addAssigned(c);
            } else {
                visit(c);
            }
            return false;
        });
    }
    /// What a body assigns to counts: a variable outside that is assigned to somewhere has another type in closures.
    void addAssigned(Node* n)
    {
        const Node* target = nullptr;
        if (n->is(Kind::BinaryExpression) && n->token && isAssignmentOperator(n->token->kind))
            target = childAt(n, 0);
        else if (n->is(Kind::PrefixUnaryExpression) || n->is(Kind::PostfixUnaryExpression))
            target = childAt(n, 0);
        else if (isForInOrOfStatement(n))
            target = childAt(n, 0);
        if (target && !target->is(Kind::PropertyAccessExpression) && !target->is(Kind::ElementAccessExpression) && !isLiteralExpression(target) &&
            !target->is(Kind::VariableDeclarationList))
            out_.append(f_.text.substr(target->pos, target->end - target->pos)).append("\x01");
        forEachChild(n, [&](Node* c) {
            addAssigned(c);
            return false;
        });
    }
    static const Node* childAt(const Node* n, int index)
    {
        const Node* found = nullptr;
        forEachChild(n, [&](Node* c) {
            found = c;
            return index-- == 0;
        });
        return found;
    }

    const SourceFile& f_;
    std::string out_;
    std::uint32_t from_ = 0;
};

/// Its declarations are seen by files that do not import it.
bool affectsEveryFile(const SourceFile& f)
{
    if (isJsonSourceFile(&f))
        return false;
    if (!isExternalOrCommonJsModule(&f) || !f.moduleAugmentations.empty() || !f.ambientModuleNames.empty())
        return true;
    return f.node && std::any_of(f.node->list.begin(), f.node->list.end(), [](const Node* s) { return s->is(Kind::NamespaceExportDeclaration); });
}

class SavedResults
{
public:
    SavedResults(const Program& program, const CheckOptions& options, unsigned checkers) : program_(program), config_(*program.loader->config)
    {
        std::string key = "1\n" + options.version + "\n" + kTypeScriptVersion + "\n" + std::to_string(checkers) + "\n" +
                          (program.useCaseSensitiveFileNames ? "1" : "0") + "\n" + relative(program.currentDirectory) + "\n";
        std::string values = writeJson(optionsToJson(config_.values));
        if (config_.directory.size() > 1)
            for (std::size_t at = 0; (at = values.find(config_.directory, at)) != std::string::npos; ++at)
                values.replace(at, config_.directory.size(), ".");
        key_ = hex(hashOf(key + values));
        const std::size_t count = program.files.size();
        now_.resize(count);
        parallelFor(count, options.threads, [&](std::size_t i, unsigned) { describe(*program_.files[i], now_[i]); });
        for (std::size_t i = 0; i < count; ++i)
            for (const FileIncludeReason& r : program.loader->info.at(program.files[i].get()).reasons)
                if (r.file)
                    addReference(now_[r.file->index], i);
    }

    /// Fills "check" with the files that must be checked again, and "errors" with the saved errors of the others. True: some of
    /// these are "shared", and then no file is checked again.
    bool read(const std::string& fileName, std::vector<bool>& check, std::vector<std::vector<Diagnostic>>& errors, std::vector<Diagnostic>& global)
    {
        Json saved;
        if (fs::readFile(fileName.c_str(), text_) != 0 || !parseJson(text_, saved) || saved["key"].string != key_ || !saved["files"].isArray())
            return false;
        const std::vector<Json>& files = saved["files"].items;
        const std::size_t count = now_.size();
        std::unordered_map<std::string, std::size_t> place;
        for (std::size_t i = 0; i < count; ++i)
            place.emplace(now_[i].name, i);
        std::vector<int> nowOf(files.size(), -1);
        std::vector<int> old(count, -1);
        int last = -1;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto it = place.find(files[i]["name"].string);
            if (it == place.end()) {
                if (files[i]["global"].boolean)
                    return false;
                continue;
            }
            // Another order of the files: the same names may now be declared by others first.
            if (int(it->second) < last)
                return false;
            last = int(it->second);
            nowOf[i] = last;
            old[it->second] = int(i);
        }
        std::vector<bool> changed(count), stale(count);
        std::vector<std::size_t> queue;
        for (std::size_t i = 0; i < count; ++i) {
            const Json* const before = old[i] < 0 ? nullptr : &files[std::size_t(old[i])];
            changed[i] = !before || (*before)["hash"].string != now_[i].hash;
            stale[i] = changed[i];
            if (before && (*before)["shape"].string == now_[i].shape && (*before)["global"].boolean == now_[i].global)
                continue;
            if (now_[i].global || (before && (*before)["global"].boolean))
                return false;
            queue.push_back(i);
        }
        // Who imports a file whose exports changed, and who imports those: the types may go through.
        std::vector<std::vector<std::size_t>> users(count);
        for (std::size_t i = 0; i < count; ++i)
            for (std::size_t r : now_[i].references)
                users[r].push_back(i);
        std::vector<bool> reached(count);
        for (std::size_t i : queue)
            reached[i] = true;
        while (!queue.empty()) {
            const std::size_t i = queue.back();
            queue.pop_back();
            stale[i] = true;
            for (std::size_t u : users[i])
                if (!reached[u]) {
                    reached[u] = true;
                    queue.push_back(u);
                }
        }
        const std::vector<bool> all = check;
        const bool moved = saved["directory"].string != config_.directory;  // messages have absolute names in them
        for (const Json& e : saved["errors"].items) {
            bool good = true;
            global.push_back(toDiagnostic(e, nowOf, changed, good));
        }
        for (std::size_t i = 0; i < count; ++i) {
            if (stale[i] || old[i] < 0)
                continue;
            const Json& before = files[std::size_t(old[i])];
            if (before["checked"].boolean != check[i] || (moved && !before["errors"].items.empty()))
                continue;
            std::vector<Diagnostic> list;
            bool good = true;
            for (const Json& e : before["errors"].items) {
                list.push_back(toDiagnostic(e, nowOf, changed, good));
                if (!good)
                    break;
            }
            if (!good)
                continue;
            errors[i] = std::move(list);
            check[i] = false;
        }
        // Nobody knows which file has to be checked to find the errors that are "shared".
        if (!saved["shared"].boolean)
            return false;
        if (std::find(check.begin(), check.end(), true) == check.end())
            return true;
        check = all;
        errors.assign(count, {});
        global.clear();
        return false;
    }

    /// Empty, or why the file could not be written.
    std::string write(const std::string& fileName, const std::vector<bool>& checked, const std::vector<std::vector<Diagnostic>>& errors,
                      const std::vector<Diagnostic>& global, bool shared)
    {
        Json files = Json::array();
        for (std::size_t i = 0; i < now_.size(); ++i) {
            Json f = Json::object();
            f.set("name", now_[i].name);
            f.set("hash", now_[i].hash);
            f.set("shape", now_[i].shape);
            if (now_[i].global)
                f.set("global", true);
            if (checked[i])
                f.set("checked", true);
            if (!errors[i].empty()) {
                Json list = Json::array();
                for (const Diagnostic& d : errors[i])
                    list.items.push_back(toJson(d));
                f.set("errors", std::move(list));
            }
            files.items.push_back(std::move(f));
        }
        Json all = Json::object();
        all.set("key", key_);
        all.set("directory", config_.directory);
        all.set("files", std::move(files));
        if (shared)
            all.set("shared", true);
        if (!global.empty()) {
            Json list = Json::array();
            for (const Diagnostic& d : global)
                list.items.push_back(toJson(d));
            all.set("errors", std::move(list));
        }
        const std::string text = writeJson(all) + "\n";
        if (text == text_)
            return {};
        const std::string directory = getDirectoryPath(fileName);
        fs::makeDirectory(directory.c_str(), 0777, true);
        const std::string part = fileName + ".tmp";
        int error = fs::writeFile(part.c_str(), text.data(), text.size());
        if (!error)
            error = fs::rename(part.c_str(), fileName.c_str());
        if (error)
            fs::unlink(part.c_str());
        return error ? fs::errorText(error) : std::string();
    }

private:
    struct Entry
    {
        std::string name, hash, shape;
        bool global = false;
        std::vector<std::size_t> references;
    };

    std::string relative(const std::string& path) const { return getRelativePathFromDirectory(config_.directory, path, program_.useCaseSensitiveFileNames); }
    static void addReference(Entry& e, std::size_t to)
    {
        if (std::find(e.references.begin(), e.references.end(), to) == e.references.end())
            e.references.push_back(to);
    }

    void describe(const SourceFile& f, Entry& e) const
    {
        e.name = relative(f.fileName);
        if (f.isDefaultLib && startsWith(f.fileName, "bundled:")) {
            e.global = true;  // (its text is as old as the program that checks)
            return;
        }
        // Where the imports lead belongs to the file: another file behind the same name is a change.
        std::vector<std::string> lines;
        const Program::Loader::FileInfo& info = program_.loader->info.at(&f);
        for (const auto* map : {&info.modules, &info.types})
            for (const auto& m : *map) {
                const ResolvedModule& r = m.second;
                lines.push_back(m.first + "\n" + (r.resolvedFileName.empty() ? "" : relative(r.resolvedFileName)) + "\n" + r.alternateResult + "\n" +
                                (r.resolutionDiagnostic ? std::to_string(r.resolutionDiagnostic->code) : "") + "\n" + (r.file ? "1" : "0"));
                if (r.file)
                    addReference(e, r.file->index);
            }
        std::sort(lines.begin(), lines.end());
        std::string more = std::to_string(int(f.impliedNodeFormat)) + f.packageJsonType + "\n";
        for (const std::string& l : lines)
            more += l + "\n";
        e.global = affectsEveryFile(f);
        e.hash = hex(hashOf(f.text) ^ hashOf(more));
        e.shape = hex(hashOf(ShapeText(f).text()) ^ hashOf(more));
    }

    Json toJson(const Diagnostic& d) const
    {
        Json j = Json::object();
        if (d.file)
            j.set("file", double(d.file->index));
        j.set("start", double(d.start));
        j.set("length", double(d.length));
        j.set("code", d.code);
        j.set("category", int(d.category));
        j.set("text", d.messageText);
        if (!d.next.empty())
            j.set("next", toJson(d.next));
        if (!d.relatedInformation.empty()) {
            Json list = Json::array();
            for (const Diagnostic& r : d.relatedInformation)
                list.items.push_back(toJson(r));
            j.set("related", std::move(list));
        }
        return j;
    }
    static Json toJson(const std::vector<DiagnosticMessageChain>& chain)
    {
        Json list = Json::array();
        for (const DiagnosticMessageChain& c : chain) {
            Json j = Json::object();
            j.set("text", c.messageText);
            j.set("code", c.code);
            j.set("category", int(c.category));
            if (!c.next.empty())
                j.set("next", toJson(c.next));
            list.items.push_back(std::move(j));
        }
        return list;
    }
    /// "good" becomes false when a place is in a file that is gone or has another text.
    Diagnostic toDiagnostic(const Json& j, const std::vector<int>& nowOf, const std::vector<bool>& changed, bool& good) const
    {
        Diagnostic d;
        if (j["file"].present()) {
            const std::size_t f = std::size_t(j["file"].number);
            if (f >= nowOf.size() || nowOf[f] < 0 || changed[std::size_t(nowOf[f])]) {
                good = false;
                return d;
            }
            d.file = program_.files[std::size_t(nowOf[f])].get();
        }
        d.start = std::uint32_t(j["start"].number);
        d.length = std::uint32_t(j["length"].number);
        if (d.file && std::size_t(d.start) + d.length > d.file->text.size())
            good = false;
        d.code = int(j["code"].number);
        d.category = Category(int(j["category"].number));
        d.messageText = j["text"].string;
        d.next = toChain(j["next"]);
        for (const Json& r : j["related"].items)
            d.relatedInformation.push_back(toDiagnostic(r, nowOf, changed, good));
        return d;
    }
    static std::vector<DiagnosticMessageChain> toChain(const Json& list)
    {
        std::vector<DiagnosticMessageChain> out;
        for (const Json& j : list.items) {
            DiagnosticMessageChain c;
            c.messageText = j["text"].string;
            c.code = int(j["code"].number);
            c.category = Category(int(j["category"].number));
            c.next = toChain(j["next"]);
            out.push_back(std::move(c));
        }
        return out;
    }

    const Program& program_;
    const ParsedConfig& config_;
    std::string key_, text_;
    std::vector<Entry> now_;
};

}  // namespace

std::string incrementalFileName(const ParsedConfig& config, bool caseSensitive)
{
    const CompilerOptions& o = config.options;
    const std::string_view suffix = ".tsbuildinfo";
    std::string name = o.tsBuildInfoFile;
    if (!name.empty()) {
        if (endsWith(name, suffix))
            name.erase(name.size() - suffix.size());
    } else {
        const std::string base = fileExtensionIs(config.fileName, ".json") ? config.fileName.substr(0, config.fileName.size() - 5) : config.fileName;
        if (o.outDir.empty())
            name = base;
        else if (o.rootDir.empty())
            name = combinePaths(o.outDir, getBaseFileName(base));
        else
            name = getNormalizedAbsolutePath(getRelativePathFromDirectory(o.rootDir, base, caseSensitive), o.outDir);
    }
    return name + ".bun-check" + std::string(suffix);
}

/// By file as it is written, capitals first, as "tsc" prints them. Without a file, those of checkers come last.
static void sortForPrinting(std::vector<Diagnostic>& all)
{
    sortAndDeduplicateDiagnostics(all);
    const auto ofChecker = [](const Diagnostic& d) {
        return d.code == Diagnostics::Cannot_find_global_type_0.code || d.code == Diagnostics::Global_type_0_must_have_1_type_parameter_s.code ||
               d.code == Diagnostics::Global_type_0_must_be_a_class_or_interface_type.code || d.code == Diagnostics::Cannot_find_global_value_0.code;
    };
    std::stable_sort(all.begin(), all.end(), [&](const Diagnostic& a, const Diagnostic& b) {
        if (!a.file && !b.file)
            return !ofChecker(a) && ofChecker(b);
        return a.file != b.file && b.file && (!a.file || a.file->fileName < b.file->fileName);
    });
}

CheckResult checkProgram(Program& program, const CheckOptions& options)
{
    CheckResult result;
    Program::Loader& loader = *program.loader;
    const std::size_t count = program.files.size();
    std::vector<bool> check(count);
    const auto wanted = [&](const SourceFile* f) { return !options.only || !f || !loader.find(f) || options.onlyFiles.count(f->path); };
    const auto canceled = [&] { return options.cancel && options.cancel->load(std::memory_order_relaxed); };
    const auto add = [&](const std::vector<Diagnostic>& errors) {
        for (const Diagnostic& d : errors)
            if (wanted(d.file))
                result.diagnostics.push_back(d);
    };
    for (std::size_t i = 0; i < count; ++i) {
        const SourceFile* const f = program.files[i].get();
        check[i] = !program.skipTypeChecking(f);
        if (check[i] && !f->isDefaultLib && wanted(f))
            ++result.checkedFiles;
    }
    // An error in text that a content mapper added has no place in the file: say so.
    const auto finish = [&] {
        for (Diagnostic& d : result.diagnostics) {
            const Program::Loader::FileInfo* info = d.file ? loader.find(d.file) : nullptr;
            std::uint32_t a, b;
            if (info && info->mapped && d.code > 0 && !info->mapped->toOriginal(d.start, d.length, a, b))
                d.next.push_back(createMessageChain(
                    Diagnostics::This_location_is_in_virtual_code_produced_by_the_content_mapper_0_and_has_no_corresponding_location_in_the_original_file,
                    {info->mapped->mapperName}));
        }
        sortForPrinting(result.diagnostics);
    };
    const auto stop = [&] {
        result.stopped = true;
        result.skippedFiles = result.checkedFiles;
        result.checkedFiles = 0;
        finish();
    };

    add(loader.config->errors);
    std::vector<Diagnostic> syntax;
    for (const Diagnostic& d : loader.mapperErrors) {
        if (loader.find(d.file))
            syntax.push_back(d);
        else
            result.diagnostics.push_back(d);
    }
    for (const auto& f : program.files) {
        if (loader.info.at(f.get()).fromProjectReference)
            continue;
        syntax.insert(syntax.end(), f->parseDiagnostics.begin(), f->parseDiagnostics.end());
        syntax.insert(syntax.end(), f->jsSyntacticDiagnostics.begin(), f->jsSyntacticDiagnostics.end());
    }
    const std::size_t before = result.diagnostics.size();
    add(syntax);
    if (result.diagnostics.size() != before) {
        stop();
        return result;
    }

    Clock::time_point start = Clock::now();
    bindProgram(program, options.threads);
    result.bindMs = msSince(start);
    start = Clock::now();

    if (!program.programDiagnostics.empty()) {
        add(program.programDiagnostics);
        parallelFor(count ? 1 : 0, 1, [&](std::size_t, unsigned) { add(Checker(program).getGlobalDiagnostics()); });
        stop();
        result.checkMs = msSince(start);
        return result;
    }

    if (libraryHasNoErrors(program))
        for (std::size_t i = 0; i < count; ++i)
            if (program.files[i]->isDefaultLib)
                check[i] = false;
    // A file is checked by the checker that its place says, whatever else is checked: some types depend on what was seen before.
    // A checker takes files that follow one another, for these share what they import: each checker makes its own types of that.
    // There are more checkers than threads: a fast core does more of them, and the types of each go when it is done.
    // A few small files are not worth a second one.
    std::size_t size = 0;
    for (std::size_t i = 0; i < count; ++i)
        size += check[i] ? program.files[i]->text.size() + 1 : 0;
    // Cap concurrent Checker workers (avoids 20x PoolMemory retention on affinity-limited machines) while keeping
    // per-Checker batches small enough (<= 48 KiB of source) that each batch's PoolMemory is recycled promptly.
    const unsigned checkerThreads = std::min<unsigned>(std::max(1u, options.threads), 8u);
    const std::size_t share = std::clamp<std::size_t>(size / checkerThreads, 8 * 1024, 48 * 1024);  // bytes of source
    std::vector<unsigned> checkerOf(count);
    std::vector<std::size_t> shareSize;
    for (std::size_t i = 0; i < count; ++i)
        if (check[i]) {
            const std::size_t own = program.files[i]->text.size() + 1;
            if (shareSize.empty() || shareSize.back() + own > share)
                shareSize.push_back(0);
            checkerOf[i] = unsigned(shareSize.size() - 1);
            shareSize.back() += own;
        }
    if (shareSize.empty())
        shareSize.push_back(0);
    const auto checkerCount = unsigned(shareSize.size());
    const std::vector<bool> checked = check;
    std::vector<std::vector<Diagnostic>> errors(count);
    std::vector<Diagnostic> lateGlobal;  // a global type that was missed only while a file was checked
    bool shared = false;
    std::unique_ptr<SavedResults> saved;
    if (!options.incrementalFile.empty()) {
        saved = std::make_unique<SavedResults>(program, options, checkerCount);
        if (!options.force)
            shared = saved->read(options.incrementalFile, check, errors, lateGlobal);
    }
    if (options.only)
        for (std::size_t i = 0; i < count; ++i)
            check[i] = check[i] && wanted(program.files[i].get());

    const bool emitsDeclarations = getEmitDeclarations(program.options);
    std::vector<double> times(count);
    std::vector<std::unique_ptr<Checker>> checkers(checkerCount);
    for (;;) {
        std::vector<std::vector<Diagnostic>> global(checkerCount);
        std::vector<unsigned> busy;
        for (unsigned t = 0; t < checkerCount; ++t)
            for (std::size_t i = 0; i < count; ++i)
                if (check[i] && checkerOf[i] == t) {
                    busy.push_back(t);
                    break;
                }
        std::stable_sort(busy.begin(), busy.end(), [&](unsigned a, unsigned b) { return shareSize[a] > shareSize[b]; });
        if (busy.empty() && !saved && count)
            busy.push_back(0);
        // A checker finds errors in files that are not its own too: "Duplicate function implementation" is in both files.
        std::vector<std::vector<std::pair<std::size_t, std::vector<Diagnostic>>>> found(busy.size());  // for each checker: by file
        PoolVector<char> foundShared(busy.size());
        std::atomic<bool> stopped{false};  // no file is checked when a global type is missing
        parallelFor(busy.size(), checkerThreads, [&](std::size_t k, unsigned) {
            const unsigned t = busy[k];
            // What a checker makes goes with it, unless it is asked for declarations too.
            const std::unique_ptr<PoolMemory> own = emitsDeclarations ? nullptr : std::make_unique<PoolMemory>();
            checkers[t] = std::make_unique<Checker>(program);
            global[t] = checkers[t]->getGlobalDiagnostics();
            if (std::any_of(global[t].begin(), global[t].end(), [&](const Diagnostic& d) { return wanted(d.file); })) {
                stopped = true;
                if (!emitsDeclarations)
                    checkers[t].reset();
                return;
            }
            for (std::size_t i = 0; i < count && !canceled(); ++i) {
                if (!check[i] || checkerOf[i] != t)
                    continue;
                const Clock::time_point began = Clock::now();
                checkers[t]->checkFile(program.files[i].get());
                times[i] = msSince(began);
            }
            for (std::size_t i = 0; i < count; ++i)
                if (check[i]) {
                    std::vector<Diagnostic> all = checkers[t]->getDiagnosticsWithoutCheck(program.files[i].get());
                    if (!all.empty())
                        found[k].emplace_back(i, std::move(all));
                }
            global[t] = checkers[t]->getGlobalDiagnostics();
            foundShared[k] = checkers[t]->foundSharedDiagnostics;
            if (!emitsDeclarations)
                checkers[t].reset();
        });
        if (canceled())
            return result;
        if (stopped) {
            add(global[busy[0]]);  // every checker finds the same ones
            stop();
            result.checkMs = msSince(start);
            return result;
        }
        const bool sharedNow = std::find(foundShared.begin(), foundShared.end(), char(1)) != foundShared.end();
        shared = shared || sharedNow;
        if (sharedNow && saved && !options.only && check != checked) {
            check = checked;  // the errors may be in files whose saved ones were taken
            errors.assign(count, {});
            lateGlobal.clear();
            continue;
        }
        for (const auto& g : global)
            lateGlobal.insert(lateGlobal.end(), g.begin(), g.end());
        for (auto& ofChecker : found)
            for (auto& [i, list] : ofChecker)
                errors[i].insert(errors[i].end(), std::make_move_iterator(list.begin()), std::make_move_iterator(list.end()));
        std::vector<std::size_t> changed;
        for (std::size_t i = 0; i < count; ++i) {
            const SourceFile& f = *program.files[i];
            if (check[i] && !(errors[i].empty() && f.bindDiagnostics.empty() && f.commentDirectives.empty() && !loader.info.at(&f).mapped))
                changed.push_back(i);
        }
        parallelFor(changed.size(), options.threads, [&](std::size_t k, unsigned) {
            const std::size_t i = changed[k];
            errors[i] = semanticDiagnostics(program, std::move(errors[i]), *program.files[i]);
        });
        break;
    }
    sortAndDeduplicateDiagnostics(lateGlobal);
    add(lateGlobal);
    for (std::size_t i = 0; i < count; ++i) {
        SourceFile* const f = program.files[i].get();
        add(errors[i]);
        if (check[i]) {
            if (!f->isDefaultLib)
                ++result.recheckedFiles;
            result.fileTimes.emplace_back(f->fileName, times[i]);
        }
        // Errors about the files that a file asks for are at its imports, and obey its directives.
        const auto included = loader.fileDiagnostics.find(f);
        if (included != loader.fileDiagnostics.end() && checked[i]) {
            std::vector<Diagnostic> list = included->second;
            std::vector<bool> used;
            applyDirectives(*f, list, used);
            add(list);
        }
    }
    // What a declaration file would have errors about is said when there is nothing else to say.
    if (emitsDeclarations && result.diagnostics.empty() && !canceled()) {
        std::vector<std::vector<Diagnostic>> ofDeclarations(count);
        parallelFor(checkerCount, options.threads, [&](std::size_t t, unsigned) {
            for (std::size_t i = 0; i < count && !canceled(); ++i) {
                SourceFile* const f = program.files[i].get();
                if (checkerOf[i] != t || f->isDeclarationFile || !wanted(f) || loader.info.at(f).fromProjectReference ||
                    program.isSourceFileFromExternalLibrary(f))
                    continue;
                if (!checkers[t])
                    checkers[t] = std::make_unique<Checker>(program);
                ofDeclarations[i] = checkers[t]->getDeclarationDiagnostics(f);
            }
        });
        for (const auto& list : ofDeclarations)
            add(list);
    }
    if (saved) {
        const std::string why = saved->write(options.incrementalFile, checked, errors, lateGlobal, shared);
        if (!why.empty() && !options.incrementalFileOptional)
            result.diagnostics.push_back(createCompilerDiagnostic(Diagnostics::Could_not_write_file_0_Colon_1, {options.incrementalFile, why}));
    }
    finish();
    result.checkMs = msSince(start);
    return result;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
