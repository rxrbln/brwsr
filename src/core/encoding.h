// Which encoding a page, sheet or script has; krnl/lib/encoding converts them
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "encoding/encoding.h"

namespace brwsr {

using encoding::Encoding, encoding::StreamDecoder, encoding::StreamEncoder;
using encoding::byte_order_mark, encoding::decode_in_place, encoding::decode_text, encoding::decode_view, encoding::encode_text;
using encoding::encoding_name, encoding::encoding_of_label, encoding::output_encoding;

// Which encoding text has before its bytes are looked at as text; None if nothing says so
Encoding type_encoding(std::string_view content_type); // the charset of a Content-Type
Encoding html_encoding(std::string_view bytes);        // of a <meta> or XML declaration in the first 1024 bytes
Encoding meta_encoding(std::string_view charset, std::string_view http_equiv, std::string_view content); // of these attributes
Encoding xml_encoding(std::string_view bytes);
// By the Content-Type, by @charset, or else what the page or sheet around it has
Encoding css_encoding(std::string_view bytes, std::string_view content_type, Encoding around);
// A classic script; `charset` is the attribute of its element
std::string script_text(std::string_view bytes, std::string_view content_type, std::string_view charset, Encoding around);

} // namespace brwsr
