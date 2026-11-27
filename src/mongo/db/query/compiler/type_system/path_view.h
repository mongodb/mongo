// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/field_ref.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/assert_util.h"

#include <concepts>
#include <string>
#include <string_view>

#include <absl/strings/str_split.h>
#include <boost/optional.hpp>

namespace mongo::pipeline::type_system {

/**
 * A non-owning view of a dot-separated path. Performs no validation beyond rejecting embedded null
 * bytes, so callers must check the path is valid for their purposes.
 * The character storage must remain valid while the view or its slices are used.
 * Empty paths have one component, and empty components are retained.
 *
 * Examples:
 *   "" -> [""]
 *   ".." -> ["", "", ""]
 *   ".a." -> ["", "a", ""]
 */
class PathView {
public:
    /**
     * References the path, normalizing empty views to a non-null empty string.
     */
    PathView(std::string_view path) : PathView(Unchecked{}, path) {
        tassert(13764301,
                "Path must not contain embedded null bytes",
                _path.find('\0') == std::string_view::npos);
    }

    /**
     * References the path. The input must outlive the view.
     */
    PathView(const std::string& path) : PathView(std::string_view{path}) {}

    /**
     * References the path. The input must outlive the view.
     */
    PathView(const char* path) : PathView(Unchecked{}, std::string_view{path}) {}

    /**
     * References the path. The input must outlive the view.
     * The template avoids ambiguity with implicit FieldPath construction from string inputs.
     */
    template <std::same_as<FieldPath> T>
    PathView(const T& path) : PathView(std::string_view{path.fullPath()}) {}

    /**
     * References the serialized path. The input must not invalidate its character storage.
     */
    PathView(const FieldRef& path) : PathView(Unchecked{}, path.dottedField()) {}

    std::string_view fullPath() const {
        return _path;
    }

    /**
     * Returns a non-owning range of components. Keep the range alive while using its iterators.
     *
     * Examples:
     *   "" -> [""]
     *   "a.b" -> ["a", "b"]
     *   "a..b" -> ["a", "", "b"]
     */
    auto components() const {
        return absl::StrSplit(_path, absl::ByChar('.'));
    }

    /**
     * Returns the first part of the path.
     *
     * Examples:
     *   "" -> ""
     *   "a.b" -> "a"
     *   ".a" -> ""
     */
    std::string_view front() const {
        return _path.substr(0, _path.find('.'));
    }

    /**
     * Removes the first part from the path. Returns boost::none when the last part is removed.
     *
     * Examples:
     *   "" -> boost::none
     *   "a" -> boost::none
     *   "a.b" -> "b"
     *   "a.b.c" -> "b.c"
     *   "a." -> ""
     */
    boost::optional<PathView> tail() const {
        const auto dot = _path.find('.');
        if (dot == std::string_view::npos) {
            return boost::none;
        }
        return PathView(Unchecked{}, _path.substr(dot + 1));
    }

    /**
     * Returns the last part of the path.
     *
     * Examples:
     *   "" -> ""
     *   "a.b" -> "b"
     *   "a." -> ""
     */
    std::string_view back() const {
        return _path.substr(_path.rfind('.') + 1);
    }

    /**
     * Removes the last part from the path. Returns boost::none when the last part is removed.
     *
     * Examples:
     *   "" -> boost::none
     *   "a" -> boost::none
     *   "a.b" -> "a"
     *   "a.b.c" -> "a.b"
     *   ".a" -> ""
     */
    boost::optional<PathView> removeLast() const {
        const auto dot = _path.rfind('.');
        if (dot == std::string_view::npos) {
            return boost::none;
        }
        return PathView(Unchecked{}, _path.substr(0, dot));
    }

    /**
     * Returns true if the path equals 'other' or is one of its prefixes, comparing whole parts.
     *
     * Examples:
     *   "a" (other = "a.b") -> true
     *   "a" (other = "ab") -> false
     *   "" (other = ".a") -> true
     */
    bool isPrefixOf(PathView other) const {
        return other._path.starts_with(_path) &&
            (other._path.size() == _path.size() || other._path[_path.size()] == '.');
    }

    /**
     * Compares the path text for equality.
     */
    bool operator==(const PathView& other) const = default;

private:
    /// Used for constructing views over paths which are known to have already been validated.
    struct Unchecked {};

    PathView(Unchecked, std::string_view path)
        : _path(path.empty() ? std::string_view{""} : path) {}

    std::string_view _path;
};

}  // namespace mongo::pipeline::type_system
