// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the language needs to know about characters beyond ASCII: case, identifiers, and the properties `\p{...}` names.
// The tables are generated; see tools/gen_unicode.py.
#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace script {
namespace internal {
namespace ecmascript {
namespace unicode {

using Ranges = std::vector<std::pair<char32_t, char32_t>>;

bool isIdStart(char32_t c);
bool isIdContinue(char32_t c);

char32_t simpleUpper(char32_t c);
char32_t simpleLower(char32_t c);
/// Simple case folding: common and simple mappings of CaseFolding.txt.
char32_t simpleFold(char32_t c);
/// The full mapping `toUpperCase` makes, which can be longer than what it maps: how many it wrote.
int fullUpper(char32_t c, char32_t out[3]);

/// Canonicalize of a pattern without the `u` flag: the upper case, unless that is several characters or leaves
/// non-ASCII for ASCII.
char32_t legacyCanonical(char32_t c);

/// Every code point that canonicalizes the way this one does, in either mode, itself included. Null when there are
/// none but itself.
const std::vector<char32_t>* caseEquivalents(char32_t c, bool foldMode);
/// Puts into `out` those of all code points from `lo` to `hi` that are not such a code point themselves.
void addCaseEquivalents(char32_t lo, char32_t hi, bool foldMode, Ranges& out);
/// Calls `each` on every set of two or more code points that canonicalize alike.
template <class Fn>
void forEachCaseGroup(bool foldMode, Fn&& each);
const std::vector<std::vector<char32_t>>& caseGroups(bool foldMode);
template <class Fn>
void forEachCaseGroup(bool foldMode, Fn&& each)
{
    for (const std::vector<char32_t>& group : caseGroups(foldMode))
        each(group);
}

/// `\p{name}` or `\p{name=value}`, into `out`; false when no such property is known. In a build without the tables only
/// the few properties that take no table are known.
bool lookupProperty(std::string_view name, std::string_view value, Ranges& out);

/// A property of strings, which `\p{name}` takes under the `v` flag only (`RGI_Emoji` and the six it is the union of):
/// its single code points into `out`, its longer strings into `strings`. False when no such property is known, as in a
/// build without the tables.
bool lookupStringProperty(std::string_view name, Ranges& out, std::vector<std::u32string>& strings);

/// `text` in a normalization form: composed (NFC, NFKC) or not (NFD, NFKD), with the compatibility mappings (NFKC, NFKD)
/// or without. A lone surrogate stays as it is. In a build without the tables the text comes back unchanged.
std::u16string normalize(std::u16string_view text, bool compose, bool compatibility, std::size_t most);
/// Whether each unit of `text` is one that this form leaves as it is in any text; false says nothing.
bool isNormal(std::u16string_view text, bool compose, bool compatibility);

}  // namespace unicode
}  // namespace ecmascript
}  // namespace internal
}  // namespace script
