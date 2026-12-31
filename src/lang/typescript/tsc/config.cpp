// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// tsconfig.json: what is in it (with "extends"), what is wrong with it, and the files it selects.
//
// The parser reads the file as JSON; this follows TypeScript's commandLineParser.ts, which reports a wrong value at its place
// in the file. The options of the command line are read here too, by the same table.
#include "script/internal/tsc/loader.hpp"

#include <algorithm>
#include <cmath>
#include <map>

#include "script/internal/tsc/utilities.hpp"
#include "sys/fs.hpp"

namespace script {
namespace internal {
namespace tsc {

namespace {

constexpr std::string_view kConfigDir = "${configDir}";

bool startsWithConfigDirTemplate(std::string_view value)
{
    return value.size() >= kConfigDir.size() && toFileNameLowerCase(value.substr(0, kConfigDir.size())) == toFileNameLowerCase(kConfigDir);
}

std::string substituteConfigDir(const std::string& value, const std::string& directory)
{
    if (!startsWithConfigDirTemplate(value))
        return value;
    return getNormalizedAbsolutePath("./" + value.substr(kConfigDir.size()), directory);
}

const char* typeName(const OptionDeclaration& d)
{
    switch (d.type) {
    case OptionDeclaration::Type::Boolean: return "boolean";
    case OptionDeclaration::Type::Number: return "number";
    case OptionDeclaration::Type::String: return "string";
    case OptionDeclaration::Type::Enum: return "enum";
    case OptionDeclaration::Type::Object: return "object";
    case OptionDeclaration::Type::List: return std::string_view(d.name) == "extends" ? "string or Array" : "Array";
    }
    return "";
}

std::string quotedNames(const char* const* names)
{
    std::string out;
    for (const char* const* n = names; *n; ++n) {
        if (!out.empty())
            out += ", ";
        out += "'" + std::string(*n) + "'";
    }
    return out;
}

/// The value of an enum in lower case, or "" when it has no such value.
std::string enumValue(const char* const* names, std::string_view text)
{
    const std::string wanted = toFileNameLowerCase(text);
    int ends = 0;
    for (const char* const* n = names; ends < 2; ++n) {
        if (!*n)
            ++ends;
        else if (wanted == *n)
            return wanted;
    }
    return {};
}

bool isNetworkPathElsewhere(std::string_view path, std::string_view directory)
{
    if (!isNetworkPath(path))
        return false;
    // A project on a network share may name its own server.
    const std::string normal = normalizeSlashes(path);
    return !isNetworkPath(directory) || toFileNameLowerCase(std::string_view(normal).substr(0, getRootLength(normal))) !=
                                            toFileNameLowerCase(directory.substr(0, getRootLength(directory)));
}

}  // namespace

Diagnostic createCompilerDiagnostic(const Message& message, const std::vector<std::string>& args)
{
    Diagnostic d;
    d.code = message.code;
    d.category = message.category;
    d.messageText = formatMessage(message, args);
    return d;
}

DiagnosticMessageChain createMessageChain(const Message& message, const std::vector<std::string>& args)
{
    DiagnosticMessageChain c;
    c.code = message.code;
    c.category = message.category;
    c.messageText = formatMessage(message, args);
    return c;
}

// ------------------------------------------------------- places in the file ---

static bool isStringLiteral(const Node* node)
{
    return node->is(Kind::StringLiteral);
}

static Node* rootObject(const SourceFile* file)
{
    if (!file || !file->node || file->node->list.empty())
        return nullptr;
    Node* root = file->node->list[0]->expression;
    if (root && root->is(Kind::ArrayLiteralExpression))
        for (Node* element : root->list)
            if (element->is(Kind::ObjectLiteralExpression))
                return element;
    return root && root->is(Kind::ObjectLiteralExpression) ? root : nullptr;
}

static std::string_view propertyName(const Node* property)
{
    const Node* name = property->name;
    return name && !name->is(Kind::ComputedPropertyName) ? str(name->text) : std::string_view();
}

Node* findProperty(const Node* object, std::string_view name, std::string_view otherName)
{
    if (object)
        for (Node* p : object->list)
            if (p->is(Kind::PropertyAssignment)) {
                const std::string_view n = propertyName(p);
                if (n == name || (!otherName.empty() && n == otherName))
                    return p;
            }
    return nullptr;
}

Node* getCompilerOptionsObject(const SourceFile* configFile, Node** property)
{
    Node* p = findProperty(rootObject(configFile), "compilerOptions");
    if (property)
        *property = p;
    return p && p->initializer && p->initializer->is(Kind::ObjectLiteralExpression) ? p->initializer : static_cast<Node*>(nullptr);
}

Node* getConfigArrayElement(const SourceFile* configFile, std::string_view property, std::string_view value)
{
    const Node* object = rootObject(configFile);
    if (!object)
        return nullptr;
    for (Node* p : object->list)
        if (p->is(Kind::PropertyAssignment) && propertyName(p) == property && p->initializer &&
            p->initializer->is(Kind::ArrayLiteralExpression))
            for (Node* element : p->initializer->list)
                if (isStringLiteral(element) && str(element->text) == value)
                    return element;
    return nullptr;
}

// ------------------------------------------------------- reading the file ---

namespace {

/// The options of the root of tsconfig.json.
const OptionDeclaration* rootOption(std::string_view name)
{
    using Type = OptionDeclaration::Type;
    static const std::vector<OptionDeclaration> kAll = {
        {"compilerOptions", "", Type::Object},
        {"typeAcquisition", "", Type::Object},
        {"extends", "", Type::List},
        {"references", "", Type::List, Type::Object},
        {"contentMappers", "", Type::List, Type::Object},
        {"files", "", Type::List},
        {"include", "", Type::List},
        {"exclude", "", Type::List},
        {"compileOnSave", "", Type::Boolean},
    };
    for (const OptionDeclaration& d : kAll)
        if (name == d.name)
            return &d;
    return nullptr;
}

const OptionDeclaration* typeAcquisitionOption(std::string_view name)
{
    using Type = OptionDeclaration::Type;
    static const std::vector<OptionDeclaration> kAll = {{"enable", "", Type::Boolean},
                                                        {"include", "", Type::List},
                                                        {"exclude", "", Type::List},
                                                        {"disableFilenameBasedTypeAcquisition", "", Type::Boolean}};
    for (const OptionDeclaration& d : kAll)
        if (name == d.name)
            return &d;
    return nullptr;
}

/// One configuration file, before what it extends is added.
struct OwnConfig
{
    OptionValues values;
    std::vector<std::string> extendedPaths;
    bool hasExtends = false;
    /// Absent: not in the file. Null: there, and says nothing (but hides what an extended file says).
    Json files, include, exclude;
    std::vector<ProjectReference> references;
    bool hasReferences = false;
    std::vector<ContentMapperConfig> contentMappers;
    bool hasContentMappers = false;
};

class ConfigReader
{
public:
    ConfigReader(FileSystem& fs, ParsedConfig& result) : fs_(fs), result_(result) {}

    std::unique_ptr<SourceFile> readSource(const std::string& fileName, bool& found)
    {
        auto file = std::make_unique<SourceFile>();
        found = fs_.readFile(fileName, file->ownedText);
        file->fileName = fileName;
        file->path = fs_.key(fileName);
        if (startsWith(file->ownedText, "\xEF\xBB\xBF"))
            file->ownedText.erase(0, 3);
        file->text = file->ownedText;
        file->scriptKind = ScriptKind::JSON;
        parseSourceFile(*file, CompilerOptions());
        return file;
    }

    /// The options, files and so on of a file with those it extends.
    OwnConfig parse(SourceFile* file, const std::string& fileName, std::vector<std::string> stack)
    {
        const std::string directory = getDirectoryPath(fileName);
        stack.push_back(fileName);
        OwnConfig own = parseOwn(file, directory);
        if (own.hasExtends) {
            OwnConfig base;
            for (const std::string& path : own.extendedPaths)
                addExtended(base, path, directory, stack);
            for (OptionValue& v : own.values)
                setOptionValue(base.values, std::move(v));
            own.values = std::move(base.values);
            if (!own.files.present())
                own.files = std::move(base.files);
            if (!own.include.present())
                own.include = std::move(base.include);
            if (!own.exclude.present())
                own.exclude = std::move(base.exclude);
            if (!own.hasContentMappers)
                own.contentMappers = std::move(base.contentMappers);
        }
        return own;
    }

private:
    void report(SourceFile* file, const Node* node, const Message& message, const std::vector<std::string>& args = {})
    {
        result_.errors.push_back(createFileDiagnostic(file, node->pos, node->end - node->pos, message, args));
    }
    void reportPath(SourceFile* file, const Node* node, std::string_view path)
    {
        result_.programErrors.push_back(createFileDiagnostic(file, node->pos, node->end - node->pos,
                                                             Diagnostics::Network_path_0_is_not_supported, {std::string(path)}));
    }
    /// The value of a property from the character after its colon on: where TypeScript reports a value that is none.
    void reportValue(SourceFile* file, const Node* property, const Node* node, const Message& message, const std::vector<std::string>& args)
    {
        std::uint32_t start = node->pos;
        if (property && property->initializer == node) {
            const std::uint32_t colon = skipTrivia(file->text, property->name->end);
            if (colon < file->text.size() && file->text[colon] == ':')
                start = colon + 1;
        }
        result_.errors.push_back(createFileDiagnostic(file, start, node->end - start, message, args));
    }

    void addExtended(OwnConfig& base, const std::string& path, const std::string& directory, const std::vector<std::string>& stack)
    {
        if (std::find(stack.begin(), stack.end(), path) != stack.end()) {
            std::string chain;
            for (auto s = std::find(stack.begin(), stack.end(), path); s != stack.end(); ++s)
                chain += *s + " -> ";
            result_.errors.push_back(createCompilerDiagnostic(Diagnostics::Circularity_detected_while_resolving_configuration_Colon_0, {chain + path}));
            return;
        }
        // A file that two others extend is read once, and says what is wrong with it once.
        auto known = extended_.find(path);
        if (known == extended_.end()) {
            bool found = false;
            std::unique_ptr<SourceFile> file = readSource(path, found);
            if (!found) {
                result_.errors.push_back(createCompilerDiagnostic(Diagnostics::Cannot_read_file_0, {path}));
                return;
            }
            SourceFile* source = file.get();
            result_.extended.push_back(std::move(file));
            if (!source->parseDiagnostics.empty()) {
                result_.errors.insert(result_.errors.end(), source->parseDiagnostics.begin(), source->parseDiagnostics.end());
                return;
            }
            known = extended_.emplace(path, parse(source, path, stack)).first;
        }
        OwnConfig extended = known->second;
        for (OptionValue& v : extended.values)
            setOptionValue(base.values, std::move(v));
        std::string difference;
        const auto take = [&](Json& to, Json& from) {
            if (!from.isArray())
                return;
            to = Json::array();
            for (Json& item : from.items) {
                if (item.isString() && !startsWithConfigDirTemplate(item.string) && !isRootedDiskPath(item.string)) {
                    if (difference.empty())
                        difference = getRelativePathFromDirectory(directory, getDirectoryPath(path), fs_.caseSensitive());
                    item.string = combinePaths(difference, item.string);
                }
                to.items.push_back(std::move(item));
            }
        };
        take(base.files, extended.files);
        take(base.include, extended.include);
        take(base.exclude, extended.exclude);
        if (extended.hasContentMappers || !extended.contentMappers.empty())
            base.contentMappers = std::move(extended.contentMappers);
    }

    /// A literal as JSON; "option" is what it is the value of, for the messages. Absent: it is no JSON.
    Json convert(SourceFile* file, const Node* node, const Node* property, const OptionDeclaration* option)
    {
        if (!node)
            return {};
        switch (node->kind) {
        case Kind::TrueKeyword: return Json(true);
        case Kind::FalseKeyword: return Json(false);
        case Kind::NullKeyword: return Json::null();
        case Kind::StringLiteral:
            if (file->text[node->pos] != '"')
                report(file, node, Diagnostics::String_literal_with_double_quotes_expected);
            return Json(str(node->text));
        case Kind::NumericLiteral: return Json(stringToNumber(str(node->text)));
        case Kind::PrefixUnaryExpression:
            if (node->op == Kind::MinusToken && node->expression->is(Kind::NumericLiteral))
                return Json(-stringToNumber(str(node->expression->text)));
            break;
        case Kind::ObjectLiteralExpression: {
            Json out = Json::object();
            for (const Node* p : node->list)
                if (checkProperty(file, p) && !propertyName(p).empty())
                    out.set(std::string(propertyName(p)), convert(file, p->initializer, p, nullptr));
            return out;
        }
        case Kind::ArrayLiteralExpression: {
            Json out = Json::array();
            for (const Node* element : node->list) {
                Json value = convert(file, element, nullptr, option);
                if (value.present())
                    out.items.push_back(std::move(value));
            }
            return out;
        }
        default: break;
        }
        report(file, node, Diagnostics::Property_value_can_only_be_string_literal_numeric_literal_true_false_null_object_literal_or_array_literal);
        if (option)
            reportValue(file, property, node, Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {option->name, typeName(*option)});
        return {};
    }

    bool checkProperty(SourceFile* file, const Node* p)
    {
        if (!p->is(Kind::PropertyAssignment)) {
            report(file, p, Diagnostics::Property_assignment_expected);
            return false;
        }
        if (p->name && (!p->name->is(Kind::StringLiteral) || file->text[p->name->pos] != '"'))
            report(file, p->name, Diagnostics::String_literal_with_double_quotes_expected);
        return true;
    }

    static bool hasType(const Json& value, OptionDeclaration::Type type)
    {
        switch (type) {
        case OptionDeclaration::Type::Boolean: return value.type == Json::Type::Bool;
        case OptionDeclaration::Type::Number: return value.isNumber();
        case OptionDeclaration::Type::String:
        case OptionDeclaration::Type::Enum: return value.isString();
        case OptionDeclaration::Type::List: return value.isArray();
        case OptionDeclaration::Type::Object: return value.isObject();
        }
        return false;
    }

    std::string pathValue(SourceFile* file, const Node* node, const std::string& value, const std::string& directory)
    {
        if (isNetworkPathElsewhere(value, directory)) {
            reportPath(file, node, value);
            return {};
        }
        if (startsWithConfigDirTemplate(value))
            return value;
        return getNormalizedAbsolutePath(value.empty() ? "." : value, directory);
    }

    /// The value of an option as "toCompilerOptions" wants it; Absent when it is wrong. A wrong one is reported.
    Json convertOption(SourceFile* file, const Node* property, const OptionDeclaration& option, const std::string& directory)
    {
        const Node* node = property->initializer;
        Json value = convert(file, node, property, &option);
        if (option.commandLineOnly) {
            report(file, property->name, Diagnostics::Option_0_can_only_be_specified_on_command_line, {option.name});
            return {};
        }
        if (!value.present() || value.type == Json::Type::Null)
            return value;
        if (!hasType(value, option.type)) {
            report(file, node, Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {option.name, typeName(option)});
            return {};
        }
        if (option.type == OptionDeclaration::Type::Enum)
            return convertEnum(file, node, option, value.string);
        if (option.type == OptionDeclaration::Type::String && option.isFilePath) {
            value.string = pathValue(file, node, value.string, directory);
            return value.string.empty() ? Json() : value;
        }
        if (option.type != OptionDeclaration::Type::List)
            return value;
        Json list = Json::array();
        const bool keepsEmpty = std::string_view(option.name) == "moduleSuffixes";
        for (std::size_t i = 0; i < value.items.size(); ++i) {
            Json& item = value.items[i];
            const Node* element = node->list[i];
            if (!hasType(item, option.element)) {
                OptionDeclaration inner = option;
                inner.type = option.element;
                report(file, element, Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {option.name, typeName(inner)});
                continue;
            }
            if (option.element == OptionDeclaration::Type::Enum)
                item = convertEnum(file, element, option, item.string);
            else if (option.isFilePath)
                item.string = pathValue(file, element, item.string, directory);
            if (item.present() && (!item.isString() || !item.string.empty() || keepsEmpty))
                list.items.push_back(std::move(item));
        }
        return list;
    }

    Json convertEnum(SourceFile* file, const Node* node, const OptionDeclaration& option, const std::string& text)
    {
        if (text.empty())
            return {};
        std::string value = enumValue(option.enumNames, text);
        if (value.empty()) {
            report(file, node, Diagnostics::Argument_for_0_option_must_be_Colon_1, {"--" + std::string(option.name), quotedNames(option.enumNames)});
            return {};
        }
        return Json(std::move(value));
    }

    void unknownOption(SourceFile* file, const Node* property, const std::vector<std::string_view>& names, const Message& unknown,
                       const Message& didYouMean)
    {
        const std::string name(propertyName(property));
        const int guess = getSpellingSuggestion(name, names.size(), [&](std::size_t i) { return names[i]; });
        if (guess >= 0)
            report(file, property->name, didYouMean, {name, std::string(names[std::size_t(guess)])});
        else
            report(file, property->name, unknown, {name});
    }

    void readCompilerOptions(SourceFile* file, const Node* object, const std::string& directory, OptionValues& values)
    {
        for (const Node* p : object->list) {
            if (!checkProperty(file, p) || propertyName(p).empty())
                continue;
            const OptionDeclaration* option = findOption(propertyName(p), false, false);
            if (!option) {
                convert(file, p->initializer, p, nullptr);
                std::vector<std::string_view> names;
                for (const OptionDeclaration& d : optionDeclarations())
                    names.push_back(d.name);
                unknownOption(file, p, names, Diagnostics::Unknown_compiler_option_0, Diagnostics::Unknown_compiler_option_0_Did_you_mean_1);
                continue;
            }
            Json value = convertOption(file, p, *option, directory);
            if (std::string_view(option->name) == "paths" && value.isObject())
                readPaths(file, p->initializer, value, directory);
            if (value.present())
                setOptionValue(values, {option, std::move(value), directory});
        }
    }

    void readPaths(SourceFile* file, const Node* object, Json& value, const std::string& directory)
    {
        for (const Node* p : object->list) {
            if (!p->is(Kind::PropertyAssignment) || !p->initializer || !p->initializer->is(Kind::ArrayLiteralExpression))
                continue;
            for (const Node* element : p->initializer->list)
                if (isStringLiteral(element) && isNetworkPathElsewhere(str(element->text), directory))
                    reportPath(file, element, str(element->text));
        }
        for (auto& m : value.members)
            for (Json& item : m.second.items)
                if (item.isString() && isNetworkPathElsewhere(item.string, directory))
                    item = Json::null();
    }

    std::string extendsPath(SourceFile* file, const Node* node, const std::string& value, const std::string& directory)
    {
        const std::string path = normalizeSlashes(value);
        if (isNetworkPathElsewhere(path, directory)) {
            reportPath(file, node, value);
            return {};
        }
        if (isRootedDiskPath(path) || startsWith(path, "./") || startsWith(path, "../")) {
            std::string full = getNormalizedAbsolutePath(path, directory);
            if (!fs_.fileExists(full) && !endsWith(full, ".json")) {
                full += ".json";
                if (!fs_.fileExists(full)) {
                    report(file, node, Diagnostics::File_0_not_found, {path});
                    return {};
                }
            }
            return full;
        }
        if (path.empty()) {
            report(file, node, Diagnostics::Compiler_option_0_cannot_be_given_an_empty_string, {"extends"});
            return {};
        }
        Resolver resolver(fs_);
        std::string found = resolver.resolveConfig(path, combinePaths(directory, "tsconfig.json"));
        if (found.empty())
            report(file, node, Diagnostics::File_0_not_found, {path});
        return found;
    }

    void readExtends(SourceFile* file, const Node* property, const std::string& directory, OwnConfig& own)
    {
        const Node* node = property->initializer;
        const OptionDeclaration& option = *rootOption("extends");
        const Json value = convert(file, node, property, &option);
        if (!value.present() || value.type == Json::Type::Null)
            return;
        own.hasExtends = true;
        own.extendedPaths.clear();
        const auto add = [&](const Node* at, const std::string& text) {
            std::string path = extendsPath(file, at, text, directory);
            if (!path.empty())
                own.extendedPaths.push_back(std::move(path));
        };
        if (value.isString()) {
            add(node, value.string);
        } else if (value.isArray()) {
            for (std::size_t i = 0; i < value.items.size(); ++i) {
                if (value.items[i].isString())
                    add(node->list[i], value.items[i].string);
                else
                    report(file, node->list[i], Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {"extends", "string"});
            }
        } else {
            report(file, node, Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {"extends", typeName(option)});
        }
    }

    void readReferences(SourceFile* file, const Node* list, const std::string& directory, OwnConfig& own)
    {
        own.references.clear();
        for (const Node* element : list->list) {
            if (!element->is(Kind::ObjectLiteralExpression))
                continue;
            const Node* path = findProperty(element, "path");
            const Node* value = path ? path->initializer : static_cast<Node*>(nullptr);
            if (!value || !isStringLiteral(value)) {
                report(file, value ? value : element, Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {"reference.path", "string"});
                continue;
            }
            if (value->text == nullptr || str(value->text).empty()) {
                report(file, value, Diagnostics::Compiler_option_0_cannot_be_given_an_empty_string, {"reference.path"});
                continue;
            }
            const std::string_view text = str(value->text);
            if (isNetworkPathElsewhere(text, directory)) {
                reportPath(file, value, text);
                continue;
            }
            ProjectReference r;
            r.originalPath = std::string(text);
            r.path = getNormalizedAbsolutePath(text, directory);
            const Node* circular = findProperty(element, "circular");
            r.circular = circular && circular->initializer && circular->initializer->is(Kind::TrueKeyword);
            own.references.push_back(std::move(r));
        }
    }

    void readContentMappers(SourceFile* file, const Node* list, OwnConfig& own)
    {
        own.contentMappers.clear();
        for (Node* element : list->list) {
            if (!element->is(Kind::ObjectLiteralExpression))
                continue;
            const auto wrong = [&](const char* name, const char* type) {
                report(file, element, Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {name, type});
            };
            ContentMapperConfig m;
            m.node = element;
            m.file = file;
            m.directory = getDirectoryPath(file->fileName);
            bool usable = true;
            const auto strings = [&](const char* property, const char* shownName, std::vector<std::string>& out, bool& has) {
                const Node* p = findProperty(element, property);
                if (!p || !p->initializer)
                    return;
                const Node* value = p->initializer;
                bool good = value->is(Kind::ArrayLiteralExpression);
                if (good)
                    for (const Node* item : value->list) {
                        good = good && isStringLiteral(item);
                        if (good)
                            out.emplace_back(str(item->text));
                    }
                if (!good) {
                    wrong(shownName, "string[]");
                    usable = false;
                }
                has = good;
            };
            const Node* package = findProperty(element, "package");
            if (!package || !package->initializer || !isStringLiteral(package->initializer) || str(package->initializer->text).empty()) {
                wrong("contentMapper.package", "string");
                usable = false;
            } else {
                m.package = std::string(str(package->initializer->text));
            }
            strings("extensions", "contentMapper.extensions", m.extensions, m.hasExtensions);
            strings("include", "contentMapper.include", m.include, m.hasInclude);
            const auto value = [&](const char* property) {
                const Node* p = findProperty(element, property);
                if (!p || !p->initializer)
                    return Json();
                const std::size_t errors = result_.errors.size();
                Json v = convert(file, p->initializer, p, nullptr);
                result_.errors.resize(errors);  // reported once already, when the whole file was read
                return v;
            };
            m.options = value("options");
            if (m.options.present() && !m.options.isObject()) {
                wrong("contentMapper.options", "object");
                usable = false;
            }
            m.outputExtensions = value("outputExtensions");
            bool goodOutput = !m.outputExtensions.present() || m.outputExtensions.type == Json::Type::Null || m.outputExtensions.isObject();
            for (const auto& o : m.outputExtensions.members)
                goodOutput = goodOutput && o.second.isString();
            if (!goodOutput) {
                wrong("contentMapper.outputExtensions", "object or null");
                usable = false;
            }
            if (usable)
                own.contentMappers.push_back(std::move(m));
        }
    }

    Json specs(SourceFile* file, const Node* property, const std::string& directory, const Json& value)
    {
        if (!value.isArray())
            return Json::null();
        const Node* list = property->initializer;
        Json out = Json::array();
        for (std::size_t i = 0; i < value.items.size(); ++i) {
            const Json& item = value.items[i];
            if (!item.isString()) {
                report(file, list->list[i], Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {std::string(propertyName(property)), "string"});
            } else if (isNetworkPathElsewhere(item.string, directory)) {
                reportPath(file, list->list[i], item.string);
            } else {
                out.items.push_back(item);
            }
        }
        return out;
    }

    OwnConfig parseOwn(SourceFile* file, const std::string& directory)
    {
        OwnConfig own;
        if (file->node->list.empty())
            return own;
        const Node* root = file->node->list[0]->expression;
        const Node* object = rootObject(file);
        // An empty file is read as a missing name, and text after the object as a list of both: the first object counts, but
        // each error does.
        if (root && !object && root->end > root->pos) {
            const bool js = getBaseFileName(file->fileName) == "jsconfig.json";
            report(file, root, Diagnostics::The_root_value_of_a_0_file_must_be_an_object, {js ? "jsconfig.json" : "tsconfig.json"});
        }
        if (root && root->is(Kind::ArrayLiteralExpression))
            for (const Node* element : root->list)
                if (element != object)
                    convert(file, element, nullptr, nullptr);
        if (!object)
            return own;
        const Node* misplaced = nullptr;
        bool hasCompilerOptions = false;
        for (const Node* p : object->list) {
            if (!checkProperty(file, p) || propertyName(p).empty())
                continue;
            const std::string name(propertyName(p));
            const OptionDeclaration* option = rootOption(name);
            if (!option) {
                convert(file, p->initializer, p, nullptr);
                if (name == "excludes")
                    report(file, p->name, Diagnostics::Unknown_option_excludes_Did_you_mean_exclude);
                if (!misplaced && findOption(name, false, false))
                    misplaced = p->name;
                continue;
            }
            if (name == "extends") {
                readExtends(file, p, directory, own);
                continue;
            }
            const Node* node = p->initializer;
            if (name == "compilerOptions" || name == "typeAcquisition") {
                hasCompilerOptions = hasCompilerOptions || name == "compilerOptions";
                if (node && node->is(Kind::ObjectLiteralExpression)) {
                    if (name == "compilerOptions")
                        readCompilerOptions(file, node, directory, own.values);
                    else
                        readTypeAcquisition(file, node, directory);
                    continue;
                }
            }
            const Json value = convert(file, node, p, option);
            const bool isNull = value.type == Json::Type::Null;
            if (value.present() && !isNull && !hasType(value, option->type))
                report(file, node, Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {option->name, typeName(*option)});
            if (name == "files") {
                own.files = specs(file, p, directory, value);
            } else if (name == "include") {
                own.include = specs(file, p, directory, value);
            } else if (name == "exclude") {
                own.exclude = specs(file, p, directory, value);
            } else if ((name == "references" || name == "contentMappers") && value.isArray()) {
                for (const Node* element : node->list)
                    if (!element->is(Kind::ObjectLiteralExpression))
                        report(file, element, Diagnostics::Compiler_option_0_requires_a_value_of_type_1, {name, "object"});
                if (name == "references") {
                    own.hasReferences = !value.items.empty();
                    readReferences(file, node, directory, own);
                } else {
                    own.hasContentMappers = true;
                    readContentMappers(file, node, own);
                }
            }
        }
        if (misplaced && !hasCompilerOptions)
            report(file, misplaced, Diagnostics::_0_should_be_set_inside_the_compilerOptions_object_of_the_config_json_file, {std::string(str(misplaced->text))});
        return own;
    }

    void readTypeAcquisition(SourceFile* file, const Node* object, const std::string& directory)
    {
        for (const Node* p : object->list) {
            if (!checkProperty(file, p) || propertyName(p).empty())
                continue;
            if (const OptionDeclaration* option = typeAcquisitionOption(propertyName(p))) {
                convertOption(file, p, *option, directory);
                continue;
            }
            convert(file, p->initializer, p, nullptr);
            unknownOption(file, p, {"enable", "include", "exclude", "disableFilenameBasedTypeAcquisition"},
                          Diagnostics::Unknown_type_acquisition_option_0, Diagnostics::Unknown_type_acquisition_option_0_Did_you_mean_1);
        }
    }

    FileSystem& fs_;
    ParsedConfig& result_;
    std::map<std::string, OwnConfig> extended_;
};

// ------------------------------------------------------------ file globs ---

bool isImplicitlyExcluded(std::string_view name, bool caseSensitive)
{
    const std::string n = caseSensitive ? std::string(name) : toFileNameLowerCase(name);
    return n == "node_modules" || n == "bower_components" || n == "jspm_packages";
}

enum class Usage : std::uint8_t { Files, Directories, Exclude };

/// One "include" or "exclude": the names of its path, some with "*" and "?".
class SpecMatcher
{
public:
    SpecMatcher(std::string_view spec, const std::string& basePath, bool caseSensitive) : caseSensitive_(caseSensitive)
    {
        parts_ = getPathComponents(removeTrailingSlash(normalizePath(combinePaths(basePath, spec))));
        const std::string& last = parts_.back();
        endsRecursive_ = last == "**";
        if (last.find_first_of(".*?") == std::string::npos) {  // a directory: all of it
            parts_.emplace_back("**");
            parts_.emplace_back("*");
        }
        if (!caseSensitive_)
            for (std::string& p : parts_)
                p = toFileNameLowerCase(p);
    }
    bool matches(const std::string& path, Usage usage) const
    {
        if (usage != Usage::Exclude && endsRecursive_)
            return false;
        std::vector<std::string> names = getPathComponents(path);
        if (!caseSensitive_)
            for (std::string& n : names)
                n = toFileNameLowerCase(n);
        if (names[0] != parts_[0])
            return false;
        return match(names, 1, 1, usage);
    }

private:
    bool match(const std::vector<std::string>& names, std::size_t name, std::size_t part, Usage usage) const
    {
        for (;; ++name, ++part) {
            if (usage == Usage::Directories && name == names.size())
                return true;
            if (part == parts_.size())
                return usage == Usage::Exclude ? true : name == names.size();
            if (parts_[part] == "**") {
                for (std::size_t n = name;; ++n) {
                    if (match(names, n, part + 1, usage))
                        return true;
                    if (n >= names.size())
                        return false;
                    if (usage != Usage::Exclude && (names[n].empty() || names[n][0] == '.' || isImplicitlyExcluded(names[n], true)))
                        return false;
                }
            }
            if (name == names.size() || !matchName(names[name], parts_[part], usage))
                return false;
        }
    }
    static bool matchName(std::string_view name, std::string_view pattern, Usage usage)
    {
        if (pattern.find_first_of("*?") == std::string_view::npos)
            return name == pattern;
        if (usage != Usage::Exclude) {
            if (isImplicitlyExcluded(name, true))
                return false;
            // A wildcard at the start matches no hidden file.
            if ((pattern[0] == '*' || pattern[0] == '?') && !name.empty() && name[0] == '.')
                return false;
        }
        return glob(name, pattern, name.size(), usage);
    }
    /// "*" matches no ".min.js" at the end of a file's name.
    static bool glob(std::string_view name, std::string_view pattern, std::size_t whole, Usage usage)
    {
        if (pattern.empty())
            return name.empty();
        if (pattern[0] == '*') {
            for (std::size_t i = 0;; ++i) {
                if (glob(name.substr(i), pattern.substr(1), whole, usage))
                    return true;
                if (i >= name.size() || (usage == Usage::Files && name.substr(i) == ".min.js"))
                    return false;
            }
        }
        if (name.empty() || (pattern[0] != '?' && pattern[0] != name[0]))
            return false;
        return glob(name.substr(1), pattern.substr(1), whole, usage);
    }

    std::vector<std::string> parts_;
    bool caseSensitive_;
    bool endsRecursive_ = false;
};

std::vector<SpecMatcher> matchers(const std::vector<std::string>& specs, const std::string& basePath, bool caseSensitive)
{
    std::vector<SpecMatcher> out;
    out.reserve(specs.size());
    for (const std::string& s : specs)
        out.emplace_back(s, basePath, caseSensitive);
    return out;
}

bool anyMatches(const std::vector<SpecMatcher>& all, const std::string& path, Usage usage)
{
    for (const SpecMatcher& m : all)
        if (m.matches(path, usage))
            return true;
    return false;
}

/// The directories to look in: the base, and those that an "include" names outside of it.
std::vector<std::string> getBasePaths(const std::string& path, const std::vector<std::string>& includes, bool caseSensitive)
{
    std::vector<std::string> bases = {path};
    std::vector<std::string> named;
    for (const std::string& include : includes) {
        const std::string absolute = isRootedDiskPath(include) ? include : normalizePath(combinePaths(path, include));
        const std::size_t wildcard = absolute.find_first_of("*?");
        if (wildcard == std::string::npos)
            named.push_back(getBaseFileName(absolute).find('.') == std::string_view::npos ? removeTrailingSlash(absolute) : getDirectoryPath(absolute));
        else
            named.push_back(absolute.substr(0, std::max(getRootLength(absolute), absolute.rfind('/', wildcard))));
    }
    std::sort(named.begin(), named.end());
    for (const std::string& n : named) {
        bool inside = false;
        for (const std::string& b : bases)
            inside = inside || containsPath(b, n, caseSensitive);
        if (!inside)
            bases.push_back(n);
    }
    return bases;
}

struct DirectoryWalk
{
    FileSystem& fs;
    const std::vector<std::string>& extensions;
    std::vector<SpecMatcher> includes, excludes;
    std::vector<std::vector<std::string>> found;  // for each include
    std::unordered_set<std::string> visited;

    void visit(const std::string& path)
    {
        if (!visited.insert(fs.key(fs.realPath(path))).second)
            return;
        const FileSystem::Directory& d = fs.directory(path);
        for (const FileSystem::Entry& e : d.entries) {
            if (e.directory)
                continue;
            const std::string name = combinePaths(path, e.name);
            const bool wanted = std::any_of(extensions.begin(), extensions.end(), [&](const std::string& x) {
                return fileExtensionIs(fs.caseSensitive() ? name : toFileNameLowerCase(name), x);
            });
            if (!wanted || anyMatches(excludes, name, Usage::Exclude))
                continue;
            for (std::size_t i = 0; i < includes.size(); ++i)
                if (includes[i].matches(name, Usage::Files)) {
                    found[i].push_back(name);
                    break;
                }
        }
        for (const FileSystem::Entry& e : d.entries) {
            if (!e.directory)
                continue;
            const std::string name = combinePaths(path, e.name);
            if (anyMatches(includes, name, Usage::Directories) && !anyMatches(excludes, name, Usage::Exclude))
                visit(name);
        }
    }
};

/// Paths in the order they came, once each; one can be taken out again.
class FileMap
{
public:
    bool has(const std::string& key) const { return index_.count(key) != 0; }
    void set(const std::string& key, std::string value)
    {
        const auto added = index_.emplace(key, values_.size());
        if (added.second)
            values_.push_back(std::move(value));
        else
            values_[added.first->second] = std::move(value);
    }
    void remove(const std::string& key)
    {
        const auto it = index_.find(key);
        if (it == index_.end())
            return;
        values_[it->second].clear();
        index_.erase(it);
    }
    void addTo(std::vector<std::string>& out) const
    {
        for (const std::string& v : values_)
            if (!v.empty())
                out.push_back(v);
    }

private:
    std::unordered_map<std::string, std::size_t> index_;
    std::vector<std::string> values_;
};

}  // namespace

std::vector<std::vector<std::string>> getSupportedExtensions(const CompilerOptions& options, const std::vector<std::string>& extra)
{
    std::vector<std::vector<std::string>> out;
    if (getAllowJSCompilerOption(options))
        out = {{".ts", ".tsx", ".d.ts", ".js", ".jsx"}, {".cts", ".d.cts", ".cjs"}, {".mts", ".d.mts", ".mjs"}};
    else
        out = {{".ts", ".tsx", ".d.ts"}, {".cts", ".d.cts"}, {".mts", ".d.mts"}};
    for (const std::string& e : extra)
        out.push_back({e});
    return out;
}

std::vector<std::string> getFileNamesFromConfigSpecs(FileSystem& fs, const FileSpecs& specs, const std::string& basePath,
                                                     const CompilerOptions& options, const std::vector<std::string>& extraExtensions,
                                                     std::size_t* literalFiles)
{
    const std::vector<std::vector<std::string>> groups = getSupportedExtensions(options, extraExtensions);
    std::vector<std::string> extensions;
    for (const auto& g : groups)
        extensions.insert(extensions.end(), g.begin(), g.end());
    if (getResolveJsonModule(options))
        extensions.push_back(".json");

    FileMap literal, wildcard, json;
    for (const std::string& f : specs.files)
        literal.set(fs.key(f), getNormalizedAbsolutePath(f, basePath));
    std::unordered_set<std::string> literalPaths;
    {
        std::vector<std::string> all;
        literal.addTo(all);
        for (const std::string& f : all)
            literalPaths.insert(fs.key(f));
    }
    if (!specs.include.empty()) {
        DirectoryWalk walk{fs, extensions, matchers(specs.include, basePath, fs.caseSensitive()),
                           matchers(specs.exclude, basePath, fs.caseSensitive()), {}, {}};
        walk.found.resize(specs.include.size());
        for (const std::string& base : getBasePaths(basePath, specs.include, fs.caseSensitive()))
            walk.visit(base);
        std::vector<std::string> jsonSpecs;
        for (const std::string& i : specs.include)
            if (endsWith(i, ".json"))
                jsonSpecs.push_back(i);
        const std::vector<SpecMatcher> jsonMatchers = matchers(jsonSpecs, basePath, fs.caseSensitive());
        const auto groupOf = [&](const std::string& file) -> const std::vector<std::string>* {
            for (const auto& g : groups)
                for (const std::string& e : g)
                    if (fileExtensionIs(file, e))
                        return &g;
            return nullptr;
        };
        const auto withExtension = [&](const std::string& file, const std::string& extension) {
            const std::string_view own = tryGetExtensionFromPath(file);
            return own.empty() ? file : file.substr(0, file.size() - own.size()) + extension;
        };
        for (const std::vector<std::string>& list : walk.found)
            for (const std::string& file : list) {
                const std::string key = fs.key(file);
                if (fileExtensionIs(file, ".json")) {
                    if (anyMatches(jsonMatchers, file, Usage::Files) && !literalPaths.count(key) && !json.has(key))
                        json.set(key, file);
                    continue;
                }
                // Of "a.ts", "a.d.ts" and "a.js" next to each other only the first counts: the others are its output.
                const std::vector<std::string>* group = groupOf(file);
                bool higher = false;
                if (group)
                    for (const std::string& e : *group) {
                        if (fileExtensionIs(file, e) && (e != ".ts" || !fileExtensionIs(file, ".d.ts")))
                            break;
                        const std::string other = fs.key(withExtension(file, e));
                        if (literalPaths.count(other) || wildcard.has(other)) {
                            if (e == ".d.ts" && (fileExtensionIs(file, ".js") || fileExtensionIs(file, ".jsx")))
                                continue;  // a ".d.ts" next to its ".js": TypeScript has always loaded both
                            higher = true;
                            break;
                        }
                    }
                if (higher)
                    continue;
                if (group)
                    for (std::size_t i = group->size(); i-- > 0;) {
                        if (fileExtensionIs(file, (*group)[i]))
                            break;
                        wildcard.remove(fs.key(withExtension(file, (*group)[i])));
                    }
                if (!literalPaths.count(key) && !wildcard.has(key))
                    wildcard.set(key, file);
            }
    }
    std::vector<std::string> out;
    literal.addTo(out);
    if (literalFiles)
        *literalFiles = out.size();
    wildcard.addTo(out);
    json.addTo(out);
    return out;
}

int matchedIncludeSpec(FileSystem& fs, const FileSpecs& specs, const std::string& basePath, const std::string& fileName)
{
    for (std::size_t i = 0; i < specs.include.size(); ++i)
        if (SpecMatcher(specs.include[i], basePath, fs.caseSensitive()).matches(fileName, Usage::Files))
            return int(i);
    return -1;
}

bool isExcludedFile(FileSystem& fs, const FileSpecs& specs, const std::string& basePath, const std::string& fileName)
{
    return anyMatches(matchers(specs.exclude, basePath, fs.caseSensitive()), fileName, Usage::Exclude);
}

bool matchesInclude(FileSystem& fs, const std::vector<std::string>& include, const std::string& basePath, const std::string& fileName)
{
    return anyMatches(matchers(include, basePath, fs.caseSensitive()), fileName, Usage::Files);
}

// --------------------------------------------------------- the whole file ---

static void checkJsonValue(SourceFile& file, const Node* node)
{
    const auto report = [&](const Node* at, const Message& message) {
        file.parseDiagnostics.push_back(createFileDiagnostic(&file, at->pos, at->end - at->pos, message));
    };
    switch (node->kind) {
    case Kind::TrueKeyword:
    case Kind::FalseKeyword:
    case Kind::NullKeyword:
    case Kind::NumericLiteral: return;
    case Kind::StringLiteral:
        if (file.text[node->pos] != '"')
            report(node, Diagnostics::String_literal_with_double_quotes_expected);
        return;
    case Kind::PrefixUnaryExpression:
        if (node->op == Kind::MinusToken && node->expression->is(Kind::NumericLiteral))
            return;
        break;
    case Kind::ObjectLiteralExpression:
        for (const Node* p : node->list) {
            if (!p->is(Kind::PropertyAssignment)) {
                report(p, Diagnostics::Property_assignment_expected);
                continue;
            }
            if (p->name && (!p->name->is(Kind::StringLiteral) || file.text[p->name->pos] != '"'))
                report(p->name, Diagnostics::String_literal_with_double_quotes_expected);
            if (p->initializer)
                checkJsonValue(file, p->initializer);
        }
        return;
    case Kind::ArrayLiteralExpression:
        for (const Node* element : node->list)
            checkJsonValue(file, element);
        return;
    default: break;
    }
    report(node, Diagnostics::Property_value_can_only_be_string_literal_numeric_literal_true_false_null_object_literal_or_array_literal);
}

void checkJsonGrammar(SourceFile& file)
{
    if (file.node && !file.node->list.empty() && file.node->list[0]->expression)
        checkJsonValue(file, file.node->list[0]->expression);
}

std::string resolveProjectReferencePath(const ProjectReference& reference)
{
    return endsWith(reference.path, ".json") ? reference.path : combinePaths(reference.path, "tsconfig.json");
}

/// "**" at the end, or ".." after "**".
static const Message* invalidSpec(std::string_view spec, bool disallowTrailingRecursion)
{
    std::string_view s = spec;
    if (!s.empty() && s.back() == '/')
        s.remove_suffix(1);
    if (disallowTrailingRecursion && (s == "**" || endsWith(s, "/**")))
        return &Diagnostics::File_specification_cannot_end_in_a_recursive_directory_wildcard_Asterisk_Asterisk_Colon_0;
    bool recursive = false;
    for (std::size_t at = 0; at <= spec.size();) {
        std::size_t end = spec.find('/', at);
        if (end == std::string_view::npos)
            end = spec.size();
        const std::string_view part = spec.substr(at, end - at);
        if (part == "**")
            recursive = true;
        else if (part == ".." && recursive)
            return &Diagnostics::File_specification_cannot_contain_a_parent_directory_that_appears_after_a_recursive_directory_wildcard_Asterisk_Asterisk_Colon_0;
        at = end + 1;
    }
    return nullptr;
}

std::shared_ptr<ParsedConfig> parseConfigFile(ConfigHost& host, const std::string& fileName, const OptionValues& commandLine, bool filesLater)
{
    auto result = std::make_shared<ParsedConfig>();
    ParsedConfig& r = *result;
    FileSystem& fs = *host.fs;
    r.fileName = fileName;
    r.directory = getDirectoryPath(fileName);
    ConfigReader reader(fs, r);
    bool found = false;
    r.file = reader.readSource(fileName, found);
    if (!found) {
        r.unreadable = true;
        r.errors.push_back(createCompilerDiagnostic(Diagnostics::Cannot_read_file_0, {fileName}));
        return result;
    }
    r.errors = r.file->parseDiagnostics;
    OwnConfig own = reader.parse(r.file.get(), fileName, {});
    r.values = std::move(own.values);
    for (const OptionValue& v : commandLine)
        setOptionValue(r.values, v);
    for (OptionValue& v : r.values) {
        if (v.option->isFilePath) {
            v.value.string = substituteConfigDir(v.value.string, r.directory);
            for (Json& item : v.value.items)
                item.string = substituteConfigDir(item.string, r.directory);
        } else if (std::string_view(v.option->name) == "paths") {
            for (auto& m : v.value.members)
                for (Json& item : m.second.items)
                    item.string = substituteConfigDir(item.string, r.directory);
        }
    }
    r.options = toCompilerOptions(r.values);
    r.options.configFilePath = fileName;
    r.references = std::move(own.references);

    FileSpecs& specs = r.specs;
    specs.hasFiles = own.files.present() && own.files.type != Json::Type::Null;
    specs.hasInclude = own.include.isArray();
    specs.hasExclude = own.exclude.present() && own.exclude.type != Json::Type::Null;
    if (specs.hasFiles && own.files.items.empty() && !own.hasReferences && !own.hasExtends) {
        const Node* files = findProperty(rootObject(r.file.get()), "files");
        const bool isEmpty = files && files->initializer && files->initializer->is(Kind::ArrayLiteralExpression) && files->initializer->list.empty();
        if (isEmpty)
            r.errors.push_back(createFileDiagnostic(r.file.get(), files->initializer->pos, files->initializer->end - files->initializer->pos,
                                                    Diagnostics::The_files_list_in_config_file_0_is_empty, {fileName}));
    }
    if (!own.exclude.present()) {
        own.exclude = Json::array();
        if (!r.options.outDir.empty())
            own.exclude.items.emplace_back(r.options.outDir);
        if (!r.options.declarationDir.empty())
            own.exclude.items.emplace_back(r.options.declarationDir);
    }
    if (!specs.hasFiles && !specs.hasInclude) {
        own.include = Json::array();
        own.include.items.emplace_back("**/*");
        specs.defaultInclude = true;
    }
    const auto validate = [&](const Json& from, bool disallowTrailingRecursion, const char* name, std::vector<std::string>& out,
                              std::vector<std::string>* asWritten) {
        for (const Json& item : from.items) {
            const Message* wrong = invalidSpec(item.string, disallowTrailingRecursion);
            if (!wrong) {
                if (asWritten)
                    asWritten->push_back(item.string);
                out.push_back(substituteConfigDir(item.string, r.directory));
            } else if (const Node* node = getConfigArrayElement(r.file.get(), name, item.string)) {
                r.errors.push_back(createFileDiagnostic(r.file.get(), node->pos, node->end - node->pos, *wrong, {item.string}));
            } else {
                r.errors.push_back(createCompilerDiagnostic(*wrong, {item.string}));
            }
        }
    };
    std::vector<std::string> excludeAsWritten;
    validate(own.include, true, "include", specs.include, &specs.includeAsWritten);
    validate(own.exclude, false, "exclude", specs.exclude, &excludeAsWritten);
    for (const Json& item : own.files.items)
        specs.files.push_back(substituteConfigDir(item.string, r.directory));

    r.contentMappers = std::move(own.contentMappers);
    r.hasContentMappers = !r.contentMappers.empty();
    for (const ContentMapperConfig& m : r.contentMappers) {
        std::vector<std::string> extensions = m.hasExtensions || !host.mapperExtensions ? m.extensions : host.mapperExtensions(m, r.directory);
        for (std::string& e : extensions)
            if (!e.empty() && e[0] == '.' && std::find(r.extraExtensions.begin(), r.extraExtensions.end(), e) == r.extraExtensions.end())
                r.extraExtensions.push_back(std::move(e));
    }
    r.findFiles = [&fs, &r, excludeAsWritten, hasReferences = own.hasReferences] {
        const FileSpecs& fileSpecs = r.specs;
        r.fileNames = getFileNamesFromConfigSpecs(fs, fileSpecs, r.directory, r.options, r.extraExtensions, &r.literalFileCount);
        if (r.fileNames.empty() && !fileSpecs.hasFiles && !hasReferences) {
            const auto list = [](const std::vector<std::string>& from) {
                Json j = Json::array();
                for (const std::string& s : from)
                    j.items.emplace_back(s);
                return writeJson(j);
            };
            r.errors.push_back(createCompilerDiagnostic(Diagnostics::No_inputs_were_found_in_config_file_0_Specified_include_paths_were_1_and_exclude_paths_were_2,
                                                        {r.fileName, list(fileSpecs.includeAsWritten), list(excludeAsWritten)}));
        }
    };
    if (!filesLater || own.hasReferences || r.hasContentMappers) {
        r.findFiles();
        r.findFiles = nullptr;
    }
    return result;
}

// --------------------------------------------------------- the command line ---

CommandLineOptionResult parseCommandLineOption(std::string_view name, std::string_view argument, const std::vector<std::string>& next,
                                               std::size_t at, const std::string& currentDirectory, OptionValues& values,
                                               std::vector<Diagnostic>& errors)
{
    using Type = OptionDeclaration::Type;
    CommandLineOptionResult result;
    const OptionDeclaration* option = findOption(name, true, true);
    if (!option) {
        std::vector<std::string_view> names;
        for (const OptionDeclaration& d : optionDeclarations())
            names.push_back(d.name);
        const int guess = getSpellingSuggestion(name, names.size(), [&](std::size_t i) { return names[i]; });
        errors.push_back(guess >= 0 ? createCompilerDiagnostic(Diagnostics::Unknown_compiler_option_0_Did_you_mean_1,
                                                               {std::string(argument), std::string(names[std::size_t(guess)])})
                                    : createCompilerDiagnostic(Diagnostics::Unknown_compiler_option_0, {std::string(argument)}));
        return result;
    }
    result.known = true;
    const bool has = at < next.size();
    const std::string value = has ? next[at] : std::string();
    const auto set = [&](Json json) { setOptionValue(values, {option, std::move(json), currentDirectory}); };
    const auto wrongEnum = [&] {
        errors.push_back(createCompilerDiagnostic(Diagnostics::Argument_for_0_option_must_be_Colon_1,
                                                  {"--" + std::string(option->name), quotedNames(option->enumNames)}));
    };
    if (has && value == "null") {
        set(Json::null());
        result.taken = 1;
        return result;
    }
    if (option->configOnly) {
        errors.push_back(createCompilerDiagnostic(Diagnostics::Option_0_can_only_be_specified_in_tsconfig_json_file_or_set_to_null_on_command_line, {option->name}));
        result.taken = has && !value.empty() && value[0] != '-' ? 1 : 0;
        return result;
    }
    if (option->type == Type::Boolean) {
        result.taken = has && (value == "false" || value == "true") ? 1 : 0;
        if (std::string_view(option->name) == "composite" && !(has && value == "false"))
            errors.push_back(createCompilerDiagnostic(Diagnostics::Option_0_can_only_be_specified_in_tsconfig_json_file_or_set_to_false_or_null_on_command_line, {option->name}));
        else
            set(Json(!(has && value == "false")));
        return result;
    }
    const auto path = [&](const std::string& p) -> std::string {
        if (!option->isFilePath)
            return p;
        if (isNetworkPathElsewhere(p, currentDirectory)) {
            errors.push_back(createCompilerDiagnostic(Diagnostics::Network_path_0_is_not_supported, {p}));
            return {};
        }
        return getNormalizedAbsolutePath(p.empty() ? "." : p, currentDirectory);
    };
    if (!has) {
        errors.push_back(createCompilerDiagnostic(Diagnostics::Compiler_option_0_expects_an_argument, {option->name}));
        if (option->type == Type::List)
            set(Json::array());
        else if (option->type == Type::Enum)
            wrongEnum();
        return result;
    }
    result.taken = 1;
    if (option->type == Type::Number) {
        const double n = stringToNumber(value);
        if (value.empty() || std::isnan(n) || n != std::floor(n))
            errors.push_back(createCompilerDiagnostic(Diagnostics::Compiler_option_0_expects_an_argument, {option->name}));
        else if (const int least = option->name == std::string_view("checkers"); n < least)
            errors.push_back(createCompilerDiagnostic(Diagnostics::Option_0_requires_value_to_be_greater_than_1, {option->name, std::to_string(least)}));
        else
            set(Json(n));
    } else if (option->type == Type::Enum) {
        const std::size_t from = value.find_first_not_of(" \t"), to = value.find_last_not_of(" \t");
        const std::string v = enumValue(option->enumNames, from == std::string::npos ? "" : value.substr(from, to - from + 1));
        if (v.empty())
            wrongEnum();
        else
            set(Json(v));
    } else if (option->type == Type::List) {
        if (!value.empty() && value[0] == '-') {  // the next option: an empty list
            set(Json::array());
            result.taken = 0;
            return result;
        }
        Json list = Json::array();
        bool wrong = false;
        for (std::size_t start = 0; start <= value.size();) {
            const std::size_t end = std::min(value.find(',', start), value.size());
            const std::size_t from = value.find_first_not_of(" \t", start), to = value.find_last_not_of(" \t", end ? end - 1 : 0);
            const std::string item = from == std::string::npos || from >= end ? std::string() : value.substr(from, to - from + 1);
            start = end + 1;
            if (item.empty() && std::string_view(option->name) != "moduleSuffixes")
                continue;
            if (option->element == Type::Enum) {
                std::string v = enumValue(option->enumNames, item);
                if (v.empty()) {
                    if (!wrong)
                        wrongEnum();
                    wrong = true;
                } else {
                    list.items.emplace_back(std::move(v));
                }
            } else {
                std::string p = path(item);
                if (!p.empty() || item.empty())
                    list.items.emplace_back(std::move(p));
            }
        }
        set(std::move(list));
    } else {
        std::string p = path(value);
        if (!p.empty() || !option->isFilePath)
            set(Json(std::move(p)));
    }
    return result;
}

}  // namespace tsc
}  // namespace internal
}  // namespace script
