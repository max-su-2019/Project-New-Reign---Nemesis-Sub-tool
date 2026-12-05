#include "PandoraPatch.h"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <Shlwapi.h>
#include <xmllite.h>
#include <wrl/client.h>

#include <algorithm>
#include <codecvt>
#include <locale>
#include <ostream>
#include <stdexcept>
#include <utility>

#pragma comment(lib, "Shlwapi.lib")
#pragma comment(lib, "XmlLite.lib")

namespace
{
    using Microsoft::WRL::ComPtr;
    using Text = std::wstring;
    using Lines = std::vector<std::string>;

    std::string Utf8(const Text& text)
    {
        return std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>>{}.to_bytes(text);
    }

    Text Trim(const Text& text)
    {
        const auto start = text.find_first_not_of(L" \t\r\n");
        if (start == Text::npos) return {};
        return text.substr(start, text.find_last_not_of(L" \t\r\n") - start + 1);
    }

    Text Escape(const Text& text)
    {
        Text escaped;
        for (const auto ch : text)
        {
            switch (ch)
            {
            case L'&': escaped += L"&amp;"; break;
            case L'<': escaped += L"&lt;"; break;
            case L'>': escaped += L"&gt;"; break;
            case L'"': escaped += L"&quot;"; break;
            default: escaped += ch; break;
            }
        }
        return escaped;
    }

    struct Location
    {
        size_t group = 0;
        size_t lineInGroup = 0;
        bool changed = false;
    };

    struct Projection
    {
        void Add(const std::string& line, Location location)
        {
            // Keep text runs on opposite sides of a patch marker distinct in the XML reader.
            xml += "<!--nemesis-line:" + std::to_string(locations.size()) + "-->";
            xml += line;
            locations.push_back(location);
        }

        std::string xml;
        std::vector<Location> locations;
    };

    bool Project(const Lines& lines, const std::string& modCode,
        Projection& original, Projection& edited)
    {
        enum class Branch { shared, original, edited };
        Branch branch = Branch::shared;
        const auto open = "<!-- MOD_CODE ~" + modCode + "~ OPEN -->";
        Location location;
        bool hasChanges = false;
        for (size_t i = 0; i < lines.size(); ++i)
        {
            const auto start = lines[i].find_first_not_of(" \t\r");
            const auto marker = start == std::string::npos ? std::string() :
                lines[i].substr(start, lines[i].find_last_not_of(" \t\r") - start + 1);
            if (marker == open && branch == Branch::shared)
            {
                branch = Branch::edited;
                location = {i, 0, true};
                hasChanges = true;
            }
            else if (marker == "<!-- ORIGINAL -->" && branch == Branch::edited)
            {
                branch = Branch::original;
                location.lineInGroup = 0;
            }
            else if (marker == "<!-- CLOSE -->" && branch != Branch::shared)
            {
                branch = Branch::shared;
            }
            else
            {
                if (marker == "<!-- ORIGINAL -->" || marker == "<!-- CLOSE -->" ||
                    marker.find("<!-- MOD_CODE ~") == 0)
                {
                    throw std::runtime_error("Invalid Nemesis patch markers");
                }
                if (branch == Branch::shared) location = {i, 0, false};
                if (branch != Branch::edited) original.Add(lines[i], location);
                if (branch != Branch::original) edited.Add(lines[i], location);
                ++location.lineInGroup;
            }
        }
        if (branch != Branch::shared) throw std::runtime_error("Unclosed Nemesis patch block");
        return hasChanges;
    }

    struct TextRun
    {
        Location location;
        Text value;
    };

    struct Element
    {
        Location start;
        Location end;
        Text tag;
        std::vector<std::pair<Text, Text>> attributes;
        std::vector<TextRun> text;
        std::vector<Element> children;

        Text ArrayCount() const
        {
            const auto count = std::find_if(attributes.begin(), attributes.end(),
                [](const std::pair<Text, Text>& attribute) { return attribute.first == L"numelements"; });
            return count == attributes.end() ? Text() : count->second;
        }

        Text Name() const
        {
            return attributes.empty() ? Text() : attributes.front().second;
        }
    };

    void CheckXml(HRESULT result)
    {
        if (FAILED(result))
        {
            throw std::runtime_error("Unable to parse a Nemesis patch branch as XML (" +
                std::to_string(static_cast<unsigned long>(result)) + ")");
        }
    }

    Text XmlName(IXmlReader& reader)
    {
        const wchar_t* value = nullptr;
        UINT length = 0;
        CheckXml(reader.GetQualifiedName(&value, &length));
        return Text(value, length);
    }

    Text XmlValue(IXmlReader& reader)
    {
        const wchar_t* value = nullptr;
        UINT length = 0;
        CheckXml(reader.GetValue(&value, &length));
        return Text(value, length);
    }

    Element Parse(const Projection& projection)
    {
        ComPtr<IStream> stream;
        stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(projection.xml.data()),
            static_cast<UINT>(projection.xml.size())));
        if (!stream) throw std::runtime_error("Unable to create an XML input stream");
        ComPtr<IXmlReader> reader;
        CheckXml(CreateXmlReader(__uuidof(IXmlReader), reinterpret_cast<void**>(reader.GetAddressOf()), nullptr));
        CheckXml(reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit));
        CheckXml(reader->SetInput(stream.Get()));

        Element document;
        std::vector<Element*> parents{&document};
        Location location;
        HRESULT result;
        XmlNodeType type;
        while ((result = reader->Read(&type)) == S_OK)
        {
            switch (type)
            {
            case XmlNodeType_Comment:
            {
                const auto marker = XmlValue(*reader.Get());
                const Text prefix = L"nemesis-line:";
                if (marker.compare(0, prefix.size(), prefix) == 0)
                {
                    location = projection.locations.at(std::stoull(marker.substr(prefix.size())));
                }
                break;
            }
            case XmlNodeType_Element:
            {
                const bool empty = reader->IsEmptyElement();
                auto& children = parents.back()->children;
                children.emplace_back();
                auto& element = children.back();
                element.start = element.end = location;
                element.tag = XmlName(*reader.Get());
                HRESULT attribute = reader->MoveToFirstAttribute();
                while (attribute == S_OK)
                {
                    element.attributes.emplace_back(XmlName(*reader.Get()), XmlValue(*reader.Get()));
                    attribute = reader->MoveToNextAttribute();
                }
                CheckXml(attribute);
                CheckXml(reader->MoveToElement());
                if (!empty) parents.push_back(&element);
                break;
            }
            case XmlNodeType_EndElement:
                parents.back()->end = location;
                parents.pop_back();
                break;
            case XmlNodeType_Text:
            case XmlNodeType_CDATA:
            {
                auto value = XmlValue(*reader.Get());
                if (!Trim(value).empty()) parents.back()->text.push_back({location, std::move(value)});
                break;
            }
            default:
                break;
            }
        }
        CheckXml(result);
        if (document.children.size() != 1 || document.children.front().tag != L"hkobject")
        {
            throw std::runtime_error("Expected one Havok object in a Nemesis node patch");
        }
        return std::move(document.children.front());
    }

    Text Serialize(const Element& element)
    {
        Text xml = L"<" + element.tag;
        for (const auto& attribute : element.attributes)
        {
            xml += L" " + attribute.first + L"=\"" + Escape(attribute.second) + L"\"";
        }
        if (element.children.empty() && element.text.empty()) return xml + L" />";
        xml += L">";
        bool first = true;
        for (const auto& run : element.text)
        {
            if (!first) xml += L' ';
            xml += Escape(run.value);
            first = false;
        }
        for (const auto& child : element.children) xml += Serialize(child);
        return xml + L"</" + element.tag + L">";
    }

    bool WithinChange(const Element& element)
    {
        return element.start.changed && element.end.changed &&
            std::all_of(element.text.begin(), element.text.end(),
                [](const TextRun& run) { return run.location.changed; }) &&
            std::all_of(element.children.begin(), element.children.end(), WithinChange);
    }

    void Require(bool condition, const char* reason, const Text& path)
    {
        if (!condition) throw std::runtime_error(std::string(reason) + ": " + Utf8(path));
    }

    void Edit(std::vector<Text>& edits, const Text& operation, const Text& path,
        const Text& content, const Text& attributes = {})
    {
        edits.push_back(L"  <" + operation + L" path=\"" + Escape(path) + L"\"" + attributes +
            (content.empty() ? L" />\n" : L">" + content + L"</" + operation + L">\n"));
    }

    Text Skip(size_t offset)
    {
        return L" skip=\"" + std::to_wstring(offset) + L"\"";
    }

    void ReplaceText(std::vector<Text>& edits, const Text& path, const Text& original,
        const Text& edited, size_t offset)
    {
        Edit(edits, L"replace", path,
            L"<old>" + Escape(original) + L"</old><new>" + Escape(edited) + L"</new>", Skip(offset));
    }

    struct Word
    {
        Text value;
        Location location;
    };

    std::vector<Word> Words(const Element& element)
    {
        std::vector<Word> words;
        for (const auto& run : element.text)
        {
            for (size_t start = run.value.find_first_not_of(L" \t\r\n"); start != Text::npos;)
            {
                const auto end = run.value.find_first_of(L" \t\r\n", start);
                words.push_back({run.value.substr(start, end - start), run.location});
                start = end == Text::npos ? Text::npos : run.value.find_first_not_of(L" \t\r\n", end);
            }
        }
        return words;
    }

    struct TextEdit
    {
        size_t offset;
        Text original;
        Text edited;
    };

    void CompareWords(std::vector<Text>& edits, const Element& original, const Element& edited,
        const Text& path)
    {
        const auto before = Words(original);
        const auto after = Words(edited);
        const bool vectorArray = (!before.empty() && before.front().value.front() == L'(') ||
            (!after.empty() && after.front().value.front() == L'(');
        Require(!vectorArray || before.size() == after.size(),
            "Pandora requires a count update for vector array length changes", path);
        std::vector<TextEdit> replacements;
        std::vector<TextEdit> removals;
        Text appended;
        size_t offset = 0;
        size_t removedLength = 0;
        size_t i = 0;
        size_t j = 0;
        size_t replacementGroup = 0;
        bool extendReplacement = false;
        const auto remove = [&]()
        {
            extendReplacement = false;
            Require(before[i].location.changed, "Text removal crosses a Nemesis patch boundary", path);
            removals.push_back({offset, before[i].value, {}});
            removedLength += before[i].value.size();
            offset += before[i++].value.size() + 1;
        };
        const auto append = [&]()
        {
            extendReplacement = false;
            Require(after[j].location.changed, "Text append crosses a Nemesis patch boundary", path);
            if (!appended.empty()) appended += L' ';
            appended += after[j++].value;
        };
        const auto match = [&]()
        {
            Require(appended.empty(), "An array addition is followed by an existing value", path);
            if (before[i].value != after[j].value)
            {
                Require(before[i].location.changed && after[j].location.changed,
                    "Text replacement crosses a Nemesis patch boundary", path);
                if (extendReplacement && replacementGroup == before[i].location.group)
                {
                    replacements.back().original += L" " + before[i].value;
                    replacements.back().edited += L" " + after[j].value;
                }
                else
                {
                    replacements.push_back({offset - removedLength, before[i].value, after[j].value});
                }
                replacementGroup = before[i].location.group;
                extendReplacement = true;
            }
            else
            {
                extendReplacement = false;
            }
            offset += before[i++].value.size() + 1;
            ++j;
        };
        while (i < before.size() || j < after.size())
        {
            if (i < before.size() && j < after.size() &&
                before[i].location.group == after[j].location.group)
            {
                auto endBefore = i + 1;
                auto endAfter = j + 1;
                const auto group = before[i].location.group;
                while (endBefore < before.size() && before[endBefore].location.group == group) ++endBefore;
                while (endAfter < after.size() && after[endAfter].location.group == group) ++endAfter;
                const auto hasSubsequence = [](const std::vector<Word>& longer, size_t first, size_t last,
                    const std::vector<Word>& shorter, size_t start, size_t end)
                {
                    for (; first < last && start < end; ++first)
                    {
                        if (longer[first].value == shorter[start].value) ++start;
                    }
                    return start == end;
                };
                if (endBefore - i > endAfter - j && hasSubsequence(before, i, endBefore, after, j, endAfter))
                {
                    while (i < endBefore)
                    {
                        if (j < endAfter && before[i].value == after[j].value) match();
                        else remove();
                    }
                }
                else if (endBefore - i < endAfter - j && hasSubsequence(after, j, endAfter, before, i, endBefore))
                {
                    while (j < endAfter)
                    {
                        if (i < endBefore && before[i].value == after[j].value) match();
                        else append();
                    }
                }
                else
                {
                    while (i < endBefore && j < endAfter) match();
                    while (i < endBefore) remove();
                    while (j < endAfter) append();
                }
            }
            else if (i < before.size() &&
                (j == after.size() || before[i].location.group < after[j].location.group))
            {
                remove();
            }
            else
            {
                append();
            }
        }
        for (auto it = replacements.rbegin(); it != replacements.rend(); ++it)
        {
            ReplaceText(edits, path, it->original, it->edited, it->offset);
        }
        for (auto it = removals.rbegin(); it != removals.rend(); ++it)
        {
            Edit(edits, L"remove", path, Escape(it->original), Skip(it->offset));
        }
        if (!appended.empty()) Edit(edits, L"append", path, Escape(appended));
    }

    Text Scalar(const Element& element)
    {
        Text value;
        for (const auto& run : element.text)
        {
            if (!value.empty()) value += L' ';
            value += run.value;
        }
        return value;
    }

    void Compare(std::vector<Text>& edits, const Element& original, const Element& edited,
        const Text& path)
    {
        Require(original.tag == edited.tag && original.Name() == edited.Name(),
            "The Nemesis branches identify different elements", path);
        // Pandora has element and text edits, but no operation for changing an attribute.
        const auto properties = [](const Element& element)
        {
            auto attributes = element.attributes;
            attributes.erase(std::remove_if(attributes.begin(), attributes.end(),
                [](const std::pair<Text, Text>& entry) { return entry.first == L"numelements"; }), attributes.end());
            return attributes;
        };
        Require(properties(original) == properties(edited), "Unsupported XML attribute change", path);

        const auto originalCount = original.ArrayCount();
        if (!originalCount.empty() || !edited.ArrayCount().empty())
        {
            // HKX2 reads object arrays from their children, but a zero count causes
            // its text, reference and string array readers to ignore appended values.
            Require(originalCount != L"0" || (edited.text.empty() &&
                std::all_of(edited.children.begin(), edited.children.end(),
                    [](const Element& child) { return child.tag == L"hkobject"; })),
                "Pandora requires a count update to populate this empty array", path);
            if (!original.text.empty() || !edited.text.empty()) CompareWords(edits, original, edited, path);
        }
        else
        {
            const auto before = Scalar(original);
            const auto after = Scalar(edited);
            if (before != after)
            {
                // Pandora's text operation normalizes whitespace and requires nonempty values.
                if (before == L"null" || Trim(before).empty() || Trim(after).empty() ||
                    Trim(before) != before || Trim(after) != after ||
                    before.find_first_of(L"\t\r\n") != Text::npos ||
                    after.find_first_of(L"\t\r\n") != Text::npos ||
                    before.find(L"  ") != Text::npos || after.find(L"  ") != Text::npos)
                {
                    Require(path.find(L'/') != Text::npos && edited.tag != L"hkobject" &&
                        original.children.empty() && edited.children.empty() &&
                        WithinChange(original) && WithinChange(edited),
                        "Scalar replacement crosses a Nemesis patch boundary", path);
                    Edit(edits, L"replace", path, Serialize(edited));
                }
                else
                {
                    const auto changed = [](const TextRun& run) { return run.location.changed; };
                    Require(path.find(L'/') != Text::npos &&
                        std::all_of(original.text.begin(), original.text.end(), changed) &&
                        std::all_of(edited.text.begin(), edited.text.end(), changed),
                        "Scalar replacement crosses a Nemesis patch boundary", path);
                    ReplaceText(edits, path, before, after, 0);
                }
            }
        }

        size_t i = 0;
        size_t j = 0;
        bool appended = false;
        std::vector<Text> removals;
        while (i < original.children.size() || j < edited.children.size())
        {
            const auto* before = i < original.children.size() ? &original.children[i] : nullptr;
            const auto* after = j < edited.children.size() ? &edited.children[j] : nullptr;
            const auto order = [](const Element& element)
            {
                return std::make_pair(element.start.group, element.start.lineInGroup);
            };
            if (before && after && before->start.group == after->start.group &&
                before->Name() == after->Name() &&
                (before->start.lineInGroup == after->start.lineInGroup || !before->Name().empty()))
            {
                Require(!appended, "An array addition is followed by an existing element", path);
                const auto name = before->Name();
                const auto key = name.empty() ? L"Element" + std::to_wstring(i) : name;
                // The v5 XML map retains surviving object-qualified paths after removals.
                Compare(edits, *before, *after, path + L"/" + key);
                ++j;
            }
            else if (before && (!after || order(*before) < order(*after)))
            {
                const auto name = before->Name();
                const auto childPath = path + L"/" +
                    (name.empty() ? L"Element" + std::to_wstring(i) : name);
                Require(WithinChange(*before), "Element removal crosses a Nemesis patch boundary", childPath);
                removals.push_back(childPath);
            }
            else
            {
                Require(after && WithinChange(*after) && path.find(L'/') != Text::npos,
                    "Element append crosses a Nemesis patch boundary", path);
                Edit(edits, L"append", path, Serialize(*after));
                appended = true;
                ++j;
                continue;
            }
            ++i;
        }
        for (auto it = removals.rbegin(); it != removals.rend(); ++it)
        {
            Edit(edits, L"remove", *it, {});
        }
    }
}

void WritePandoraPatch(std::ostream& output, const std::string& modCode,
    const std::vector<std::vector<std::string>>& nodes, const std::vector<std::string>& priorityNodes)
{
    output << "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<patch>\n";
    for (const auto& lines : nodes)
    {
        Projection original;
        Projection edited;
        try
        {
            std::vector<Text> edits;
            if (Project(lines, modCode, original, edited))
            {
                const auto before = Parse(original);
                const auto name = before.Name();
                Compare(edits, before, Parse(edited), name);
                // The v5 dispatcher applies each operation group backwards for priority graph nodes.
                if (std::find(priorityNodes.begin(), priorityNodes.end(), Utf8(name)) != priorityNodes.end())
                {
                    std::reverse(edits.begin(), edits.end());
                }
            }
            else
            {
                const auto node = Parse(edited);
                const Text prefix = L"#" + Text(modCode.begin(), modCode.end()) + L"$";
                Require(node.Name().compare(0, prefix.size(), prefix) == 0,
                    "Expected a new Nemesis node ID", node.Name());
                Edit(edits, L"insert", {}, Serialize(node));
            }
            for (const auto& edit : edits) output << Utf8(edit);
        }
        catch (const std::exception& error)
        {
            const auto first = std::find_if(lines.begin(), lines.end(),
                [](const std::string& line) { return line.find("<hkobject ") != std::string::npos; });
            if (first == lines.end()) throw;
            throw std::runtime_error(std::string(error.what()) + " in " + *first);
        }
    }
    output << "</patch>\n";
}
