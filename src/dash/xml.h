// xml.h — Step C1.7: just enough XML to read a DASH manifest.
//
// A manifest uses a small part of XML:
//
//   <?xml version="1.0"?>                      declaration: skipped
//   <!-- comment -->                           skipped
//   <MPD type="static">                        element with attributes
//     <BaseURL>./</BaseURL>                    element with text
//     <Representation id="v1" width="320"/>    empty element
//   </MPD>
//
// Read: elements, attributes in " or ', text, the five entities (&amp; &lt;
// &gt; &quot; &apos;) and numeric ones (&#38; &#x26;). Rejected, because a
// manifest has no use for them and they are where XML parsers get attacked:
// <!DOCTYPE> (entity definitions), CDATA, processing instructions inside the
// document. Nesting is limited.
//
// Names keep their prefix ("xsi:schemaLocation"); namespaces are not resolved.

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wr::dash {

struct XmlElement {
  std::string name;
  std::vector<std::pair<std::string, std::string>> attributes;
  std::vector<XmlElement> children;
  std::string text;  // character data directly inside this element, trimmed

  const std::string* attribute(std::string_view name) const;
  const XmlElement* child(std::string_view name) const;  // the first one
};

// The root element. nullopt and "line N: ..." if the input is not well-formed
// (or uses something from the rejected list).
std::optional<XmlElement> parse_xml(std::string_view text, std::string* error = nullptr);

}  // namespace wr::dash
