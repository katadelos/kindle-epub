#include "reader/document.hpp"
#include "reader/css.hpp"
#include "reader/text.hpp"

#include "epub/xml.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <sstream>
#include <vector>

#include "epub/error.hpp"
#include "epub/path.hpp"

namespace kindle_epub {
namespace reader {
namespace {

void setAttribute(xmlNodePtr node, xmlAttrPtr attr, const std::string& value) {
    if (attr->ns != nullptr) {
        xmlSetNsProp(node, attr->ns, attr->name, reinterpret_cast<const xmlChar*>(value.c_str()));
    } else {
        xmlSetProp(node, attr->name, reinterpret_cast<const xmlChar*>(value.c_str()));
    }
}

std::string serializeChildren(xmlDocPtr document, xmlNodePtr parent) {
    if (parent == nullptr || parent->children == nullptr) {
        return {};
    }
    std::unique_ptr<xmlBuffer, decltype(&xmlBufferFree)> buffer(xmlBufferCreate(), &xmlBufferFree);
    if (buffer == nullptr) {
        throw epub::Error(epub::ErrorCode::InvalidDocument,
                          "cannot allocate an XML serialization buffer");
    }
    for (xmlNodePtr child = parent->children; child != nullptr; child = child->next) {
        if (xmlNodeDump(buffer.get(), document, child, 0, 0) < 0) {
            throw epub::Error(epub::ErrorCode::InvalidDocument,
                              "cannot serialize EPUB content document");
        }
    }
    return {reinterpret_cast<const char*>(xmlBufferContent(buffer.get())),
            static_cast<std::size_t>(xmlBufferLength(buffer.get()))};
}

std::string escapeAttribute(const std::string& value) {
    std::string result;
    for (const char character : value) {
        switch (character) {
        case '&':
            result += "&amp;";
            break;
        case '<':
            result += "&lt;";
            break;
        case '>':
            result += "&gt;";
            break;
        case '\"':
            result += "&quot;";
            break;
        default:
            result.push_back(character);
            break;
        }
    }
    return result;
}

std::string allocateAid(std::uint64_t& nextAid) {
    if (nextAid == std::numeric_limits<std::uint64_t>::max()) {
        throw epub::Error(epub::ErrorCode::LimitExceeded,
                          "EPUB addressable element ID space is exhausted");
    }
    std::uint64_t value = nextAid++;
    static const char digits[] = "0123456789ABCDEFGHIJKLMNOPQRSTUV";
    const std::size_t radix = sizeof(digits) - 1;
    std::string result;
    do {
        result.push_back(digits[value % radix]);
        value /= radix;
    } while (value != 0);
    std::reverse(result.begin(), result.end());
    return result;
}

bool isHtmlVoidName(const std::string& name) {
    static const char* const names[] = {"area",
                                        "base",
                                        "br",
                                        "col",
                                        "embed",
                                        "hr",
                                        "img",
                                        "input",
                                        "link",
                                        "meta",
                                        "param",
                                        "source",
                                        "track",
                                        "wbr"};
    return std::any_of(std::begin(names), std::end(names), [&name](const char* candidate) {
        return name == candidate;
    });
}

bool isHtmlVoidElement(xmlNodePtr node) {
    return isHtmlVoidName(epub::xml::nodeName(node));
}

// libxml2 serializes empty XML elements as <tag/>. WebKit parses skeleton and
// fragment HTML with HTML rules where non-void self-closing tags are not
// closed (an empty <title/> or <style/> can swallow the rest of the head).
std::string expandEmptyElements(const std::string& html) {
    std::string output;
    output.reserve(html.size());
    std::size_t cursor = 0;
    while (cursor < html.size()) {
        if (html[cursor] != '<') {
            output.push_back(html[cursor++]);
            continue;
        }
        if (cursor + 4 <= html.size() && html.compare(cursor, 4, "<!--") == 0) {
            const std::size_t end = html.find("-->", cursor + 4);
            if (end == std::string::npos) {
                output.append(html, cursor, std::string::npos);
                break;
            }
            output.append(html, cursor, end + 3 - cursor);
            cursor = end + 3;
            continue;
        }
        if (cursor + 1 >= html.size() || html[cursor + 1] == '!' ||
            html[cursor + 1] == '?' || html[cursor + 1] == '/') {
            const std::size_t end = html.find('>', cursor + 1);
            if (end == std::string::npos) {
                output.append(html, cursor, std::string::npos);
                break;
            }
            output.append(html, cursor, end + 1 - cursor);
            cursor = end + 1;
            continue;
        }
        std::size_t end = cursor + 1;
        char quote = 0;
        while (end < html.size()) {
            const char character = html[end];
            if (quote != 0) {
                if (character == quote) {
                    quote = 0;
                }
            } else if (character == '"' || character == '\'') {
                quote = character;
            } else if (character == '>') {
                break;
            }
            ++end;
        }
        if (end >= html.size()) {
            output.append(html, cursor, std::string::npos);
            break;
        }
        std::size_t slash = end;
        while (slash > cursor + 1 &&
               std::isspace(static_cast<unsigned char>(html[slash - 1])) != 0) {
            --slash;
        }
        const bool selfClosing = slash > cursor + 1 && html[slash - 1] == '/';
        std::size_t nameEnd = cursor + 1;
        while (nameEnd < end && std::isspace(static_cast<unsigned char>(html[nameEnd])) == 0 &&
               html[nameEnd] != '/' && html[nameEnd] != '>') {
            ++nameEnd;
        }
        const std::string name =
            epub::lowercaseAscii(html.substr(cursor + 1, nameEnd - cursor - 1));
        if (selfClosing && !isHtmlVoidName(name)) {
            std::size_t tagEnd = slash - 1;
            while (tagEnd > nameEnd &&
                   std::isspace(static_cast<unsigned char>(html[tagEnd - 1])) != 0) {
                --tagEnd;
            }
            output.append(html, cursor, tagEnd - cursor);
            output += "></";
            output += name;
            output += '>';
        } else {
            output.append(html, cursor, end + 1 - cursor);
        }
        cursor = end + 1;
    }
    return output;
}

void assignAidAttributes(xmlNodePtr node, std::uint64_t& nextAid) {
    for (xmlNodePtr current = node; current != nullptr; current = current->next) {
        // Stock KF8 does not make HTML void elements addressable and does not
        // consume an AID ordinal for them. Keeping them in the sequence shifts
        // every later AID and corrupts WebReader's cross-fragment page graph.
        if (current->type == XML_ELEMENT_NODE && !isHtmlVoidElement(current)) {
            const std::string aid = allocateAid(nextAid);
            xmlSetProp(current,
                       reinterpret_cast<const xmlChar*>("aid"),
                       reinterpret_cast<const xmlChar*>(aid.c_str()));
        }
        assignAidAttributes(current->children, nextAid);
    }
}

bool isUnsafeElement(xmlNodePtr node) {
    const std::string name = epub::xml::nodeName(node);
    if (name == "script" || name == "iframe" || name == "object" || name == "embed" ||
        name == "applet") {
        return true;
    }
    return name == "meta" &&
           epub::lowercaseAscii(epub::trimAscii(epub::xml::attribute(node, "http-equiv"))) ==
               "refresh";
}

bool isLinkAttribute(const std::string& element, const std::string& attribute) {
    return attribute == "href" && (element == "a" || element == "area");
}

bool isResourceAttribute(const std::string& element, const std::string& attribute) {
    if (attribute == "src" || attribute == "poster" || attribute == "data") {
        return true;
    }
    return attribute == "href" && (element == "link" || element == "image" || element == "use");
}

void rewriteLinkAttribute(xmlNodePtr node,
                          xmlAttrPtr attribute,
                          const std::string& documentPath,
                          const InternalLinkMapper& mapper) {
    try {
        const epub::Reference reference =
            epub::resolveReference(documentPath, epub::xml::attributeValue(attribute));
        if (!reference.isExternal()) {
            setAttribute(node, attribute, mapper(reference.path(), reference.fragment()));
        }
    } catch (const epub::Error&) {
        xmlRemoveProp(attribute);
    }
}

void rewriteResourceAttribute(xmlNodePtr node,
                              xmlAttrPtr attribute,
                              const std::string& documentPath,
                              const ResourceLinkMapper& mapper) {
    const std::string value = epub::xml::attributeValue(attribute);
    try {
        const epub::Reference reference = epub::resolveReference(documentPath, value);
        if (reference.isExternal()) {
            static const char dataScheme[] = "data:";
            if (epub::lowercaseAscii(value).compare(0, sizeof(dataScheme) - 1, dataScheme) != 0) {
                xmlRemoveProp(attribute);
            }
            return;
        }
        const std::string mapped = mapper(reference.path());
        if (mapped.empty()) {
            xmlRemoveProp(attribute);
        } else {
            setAttribute(node, attribute, mapped);
        }
    } catch (const epub::Error&) {
        xmlRemoveProp(attribute);
    }
}

void sanitizeAttributes(xmlNodePtr node,
                        const std::string& documentPath,
                        const InternalLinkMapper& internalLinkMapper,
                        const ResourceLinkMapper& resourceLinkMapper) {
    const std::string element = epub::xml::nodeName(node);
    for (xmlAttrPtr attribute = node->properties; attribute != nullptr;) {
        // Rewriting can remove an attribute, so save the next one first.
        xmlAttrPtr next = attribute->next;
        const std::string name =
            attribute->name == nullptr
                ? std::string()
                : epub::lowercaseAscii(reinterpret_cast<const char*>(attribute->name));
        const bool epubAttribute = attribute->ns != nullptr && attribute->ns->href != nullptr &&
                                   std::strcmp(reinterpret_cast<const char*>(attribute->ns->href),
                                               "http://www.idpf.org/2007/ops") == 0;
        const bool eventHandler = name.size() > 2 && name.compare(0, 2, "on") == 0;
        if (epubAttribute || eventHandler) {
            xmlRemoveProp(attribute);
        } else if (name == "style") {
            const std::string rewritten = rewritePaginationCss(rewriteCssUrls(
                epub::xml::attributeValue(attribute), documentPath, resourceLinkMapper));
            setAttribute(node, attribute, rewritten);
        } else if (isLinkAttribute(element, name)) {
            rewriteLinkAttribute(node, attribute, documentPath, internalLinkMapper);
        } else if (isResourceAttribute(element, name)) {
            rewriteResourceAttribute(node, attribute, documentPath, resourceLinkMapper);
        }
        attribute = next;
    }
}

void rewriteStyleElement(xmlNodePtr node,
                         const std::string& documentPath,
                         const ResourceLinkMapper& resourceLinkMapper) {
    for (xmlNodePtr child = node->children; child != nullptr; child = child->next) {
        if (child->type != XML_TEXT_NODE && child->type != XML_CDATA_SECTION_NODE) {
            continue;
        }
        const std::string source = child->content == nullptr
                                       ? std::string()
                                       : reinterpret_cast<const char*>(child->content);
        const std::string rewritten =
            rewritePaginationCss(rewriteCssUrls(source, documentPath, resourceLinkMapper));
        xmlNodeSetContent(child, reinterpret_cast<const xmlChar*>(rewritten.c_str()));
    }
}

void sanitizeAndRewrite(xmlNodePtr node,
                        const std::string& documentPath,
                        const InternalLinkMapper& internalLinkMapper,
                        const ResourceLinkMapper& resourceLinkMapper) {
    for (xmlNodePtr current = node; current != nullptr;) {
        xmlNodePtr next = current->next;
        if (current->type == XML_ELEMENT_NODE && isUnsafeElement(current)) {
            xmlUnlinkNode(current);
            xmlFreeNode(current);
            current = next;
            continue;
        }
        if (current->type == XML_ELEMENT_NODE) {
            sanitizeAttributes(current, documentPath, internalLinkMapper, resourceLinkMapper);
            if (epub::xml::isElement(current, "style")) {
                rewriteStyleElement(current, documentPath, resourceLinkMapper);
            }
        }
        sanitizeAndRewrite(current->children, documentPath, internalLinkMapper, resourceLinkMapper);
        current = next;
    }
}

} // namespace

// The existing API names the path and source separately without changing their string types.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
ParsedContentDocument parseContentDocument(const std::string& archivePath,
                                     const std::string& bytes,
                                     std::uint32_t index,
                                     std::uint64_t& nextAid,
                                     const InternalLinkMapper& internalLinkMapper,
                                     const ResourceLinkMapper& resourceLinkMapper,
                                     bool buildWordIndex) {
    const std::string canonicalPath = epub::canonicalArchivePath(archivePath);
    if (!internalLinkMapper || !resourceLinkMapper) {
        throw epub::Error(epub::ErrorCode::InvalidDocument,
                          "content rewriting requires both link mappers");
    }
    auto document = epub::xml::parse(
        bytes, canonicalPath, epub::xml::ParseMode::XmlOrHtml, epub::ErrorCode::InvalidDocument);
    xmlNodePtr root = xmlDocGetRootElement(document.get());
    xmlNodePtr head = epub::xml::findElement(root, "head");
    xmlNodePtr body = epub::xml::findElement(root, "body");
    if (body == nullptr) {
        throw epub::Error(epub::ErrorCode::InvalidDocument,
                          "EPUB spine document has no body: " + archivePath);
    }
    if (head == nullptr) {
        head = xmlNewNode(nullptr, reinterpret_cast<const xmlChar*>("head"));
        if (head == nullptr || xmlAddPrevSibling(body, head) == nullptr) {
            throw epub::Error(epub::ErrorCode::InvalidDocument,
                              "cannot create EPUB head element");
        }
    }
    // WebReader fragLoader loops forever when a skeleton has an empty title
    // element (for example serialized from <title></title> as <title/>).
    xmlNodePtr title = epub::xml::findElement(head, "title");
    if (title == nullptr) {
        title = xmlNewNode(nullptr, reinterpret_cast<const xmlChar*>("title"));
        if (title == nullptr) {
            throw epub::Error(epub::ErrorCode::InvalidDocument,
                              "cannot create EPUB title element");
        }
        xmlNodeSetContent(title, reinterpret_cast<const xmlChar*>("EPUB"));
        xmlAddChild(head, title);
    } else {
        xmlChar* titleText = xmlNodeGetContent(title);
        const bool emptyTitle =
            titleText == nullptr ||
            epub::trimAscii(reinterpret_cast<const char*>(titleText)).empty();
        if (titleText != nullptr) {
            xmlFree(titleText);
        }
        if (emptyTitle) {
            xmlNodeSetContent(title, reinterpret_cast<const xmlChar*>("EPUB"));
        }
    }

    sanitizeAndRewrite(root, archivePath, internalLinkMapper, resourceLinkMapper);

    ParsedContentDocument parsed;
    ContentDocument& result = parsed.document;
    result.path = canonicalPath;
    result.index = index;
    result.placeholderId = allocateAid(nextAid);
    xmlSetProp(body,
               reinterpret_cast<const xmlChar*>("aid"),
               reinterpret_cast<const xmlChar*>(result.placeholderId.c_str()));
    assignAidAttributes(body->children, nextAid);

    parsed.content = std::make_shared<LoadedDocument>();
    LoadedDocument& content = *parsed.content;
    content.fragment = expandEmptyElements(serializeChildren(document.get(), body));
    if (epub::trimAscii(content.fragment).empty()) {
        content.fragment = "<span></span>";
    }

    std::ostringstream skeleton;
    skeleton << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
             << "<html xmlns=\"http://www.w3.org/1999/xhtml\"><head>";
    if (head != nullptr) {
        skeleton << expandEmptyElements(serializeChildren(document.get(), head));
    }
    skeleton << "</head><body aid=\"" << escapeAttribute(result.placeholderId) << "\"";
    const char* copiedAttributes[] = {"class", "style", "lang", "dir"};
    for (const char* attribute : copiedAttributes) {
        const std::string value = epub::xml::attribute(body, attribute);
        if (!value.empty()) {
            skeleton << ' ' << attribute << "=\"" << escapeAttribute(value) << "\"";
        }
    }
    skeleton << '>';
    content.skeleton = skeleton.str();
    content.fragmentInsertionOffset = content.skeleton.size();
    content.skeleton += "</body></html>";

    if (buildWordIndex) {
        indexDocumentText(result, content);
    } else {
        indexDocumentAnchors(result, content.fragment);
    }
    return parsed;
}

} // namespace reader

} // namespace kindle_epub
