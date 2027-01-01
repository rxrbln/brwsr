// What stands before the root element of XML: entities of an internal DTD
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <string_view>
#include <unordered_map>

namespace brwsr {

using XmlEntities = std::unordered_map<std::string, std::string>;

// Position behind the doctype that pos is in; collects the entities with a text of their own
size_t xml_doctype_end(std::string_view xml, size_t pos, XmlEntities& entities);

// `xml` with these entities replaced, before it is parsed; false if it grows out of all proportion
bool expand_xml_entities(std::string_view xml, const XmlEntities& entities, std::string& out);

// Name of the root element, empty if something else comes first
std::string_view xml_root_name(std::string_view xml);

} // namespace brwsr
