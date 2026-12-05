#include "HKX_Extractor.h"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <algorithm>
#include <cstdio>
#include <limits>
#include <locale>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <vector>

#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/process/system.hpp>
#include <boost/property_tree/xml_parser.hpp>

#include "src/FillFunction.h"
#include "AnimData/animdatacore.h"
#include "AnimSetData/animsetdatacore.h"
#include "PandoraPatch.h"

namespace fs = boost::filesystem;

namespace
{
	std::mutex patchMutex;
	thread_local char lastError[4096] = {};

	bool Fail(const char* message, const char* detail = nullptr) noexcept
	{
		if (!lastError[0])
		{
			if (detail && *detail)
			{
				std::snprintf(lastError, sizeof(lastError), "%s: %s", message, detail);
			}
			else
			{
				std::snprintf(lastError, sizeof(lastError), "%s", message);
			}
		}
		return false;
	}

	struct PatchState
	{
		~PatchState()
		{
			const auto& message = PatchErrorMessage();
			if (!message.empty())
			{
				Fail(message.c_str());
			}
			ResetPatchState();
		}
	};

	struct PatchWorkspace
	{
		fs::path directory;
		bool keepBackups = false;

		explicit PatchWorkspace(const fs::path& output)
			: directory(output / fs::unique_path(L".hkx-extractor-%%%%-%%%%-%%%%-%%%%"))
		{
			if (!fs::create_directory(directory))
			{
				throw std::runtime_error("Unable to create a patch workspace");
			}
		}

		~PatchWorkspace()
		{
			if (!keepBackups)
			{
				boost::system::error_code ignored;
				fs::remove_all(directory, ignored);
			}
		}
	};

	enum class InputType { unknown, behavior, animData, animSetData };
	enum class HavokKind { unknown, behavior, character };

	struct PatchInput
	{
		vecstr lines;
		InputType type = InputType::unknown;
	};

	std::string NormalizeModCode(const char* modCode)
	{
		std::string code(modCode);
		if (code.size() < 4 || code.size() > 6)
		{
			throw std::invalid_argument("Expected a mod code of 4 to 6 ASCII letters or digits");
		}
		for (auto& ch : code)
		{
			if (ch >= 'A' && ch <= 'Z')
			{
				ch += 'a' - 'A';
			}
			if ((ch < 'a' || ch > 'z') && (ch < '0' || ch > '9'))
			{
				throw std::invalid_argument("Invalid mod code");
			}
		}
		return code;
	}

	PatchInput ReadInput(const fs::path& path)
	{
		fs::ifstream file(path, std::ios::binary);
		if (!file)
		{
			throw std::runtime_error("Unable to open patch input");
		}

		PatchInput input;
		for (std::string line; std::getline(file, line);)
		{
			if (!line.empty() && line.back() == '\r')
			{
				line.pop_back();
			}
			input.lines.push_back(std::move(line));
		}
		if (file.bad())
		{
			throw std::runtime_error("Unable to read patch input");
		}

		if (!input.lines.empty() && input.lines.front().compare(0, 3, "\xef\xbb\xbf") == 0)
		{
			input.lines.front().erase(0, 3);
		}
		for (size_t i = 0; i < input.lines.size() && i < 4; ++i)
		{
			if (input.lines[i].find("<hkpackfile") != std::string::npos)
			{
				input.type = InputType::behavior;
				return input;
			}
		}

		if (input.lines.size() >= 2 && !input.lines[0].empty()
			&& input.lines[0].find_first_not_of("0123456789") == std::string::npos
			&& std::stoull(input.lines[0]) < input.lines.size())
		{
			const auto& firstProject = input.lines[1];
			if (boost::ends_with(firstProject, ".txt"))
			{
				input.type = firstProject.find('\\') == std::string::npos
					? InputType::animData : InputType::animSetData;
			}
		}
		return input;
	}

	fs::path FindConverter()
	{
		HMODULE module = nullptr;
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
			| GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&GenerateBehaviorPatchFiles), &module))
		{
			std::wstring dllPath(32768, L'\0');
			const DWORD length = GetModuleFileNameW(module, &dllPath[0], static_cast<DWORD>(dllPath.size()));
			if (length > 0 && length < dllPath.size())
			{
				dllPath.resize(length);
				const auto converter = fs::path(dllPath).parent_path() / L"hkxcmd.exe";
				if (fs::is_regular_file(converter))
				{
					return converter;
				}
			}
		}

		const auto converter = fs::absolute(L"hkxcmd.exe");
		if (!fs::is_regular_file(converter))
		{
			throw std::runtime_error("Unable to locate hkxcmd.exe");
		}
		return converter;
	}

	PatchInput LoadInput(const fs::path& source, const fs::path& converted)
	{
		if (!boost::iequals(source.extension().native(), L".hkx"))
		{
			return ReadInput(source);
		}

		{
			fs::ifstream probe(source, std::ios::binary);
			constexpr char packfileMagic[] = "\x57\xe0\xe0\x57\x10\xc0\xc0\x10";
			char header[17] = {};
			probe.read(header, sizeof(header));
			// Havok packfiles store their pointer size in bytes at offset 0x10.
			if (probe.gcount() == sizeof(header) &&
				std::equal(packfileMagic, packfileMagic + sizeof(packfileMagic) - 1, header) &&
				header[16] != 4)
			{
				throw std::runtime_error("Only 32-bit binary HKX packfiles are supported");
			}
		}

		// Normalize every .hkx input, including XML, to the layout expected by the node reader.
		const auto converter = FindConverter();
		const int exitCode = boost::process::system(converter, L"convert", L"-v:XML", source.native(), converted.native());
		if (exitCode != 0)
		{
			throw std::runtime_error("hkxcmd.exe exited with code " + std::to_string(exitCode));
		}
		if (!fs::is_regular_file(converted))
		{
			throw std::runtime_error("hkxcmd.exe did not create a converted file");
		}
		return ReadInput(converted);
	}

	std::string ReadBehaviorRoot(const vecstr& lines, HavokKind* kind = nullptr)
	{
		std::stringstream xml;
		for (const auto& line : lines)
		{
			xml << line << '\n';
		}
		boost::property_tree::ptree document;
		boost::property_tree::read_xml(xml, document);
		const auto& packfile = document.get_child("hkpackfile");
		const auto root = packfile.get<std::string>("<xmlattr>.toplevelobject");
		if (root.size() < 2 || root[0] != '#' || root.find_first_not_of("0123456789", 1) != std::string::npos)
		{
			throw std::runtime_error("Invalid Behavior root node");
		}
		for (const auto& section : packfile)
		{
			if (section.first != "hksection")
			{
				continue;
			}
			for (const auto& object : section.second)
			{
				if (object.first == "hkobject" && object.second.get("<xmlattr>.name", "") == root)
				{
					if (kind)
					{
						for (const auto& member : object.second)
						{
							if (member.second.get("<xmlattr>.name", "") != "namedVariants") continue;
							for (const auto& variant : member.second)
							{
								for (const auto& field : variant.second)
								{
									if (field.second.get("<xmlattr>.name", "") != "className") continue;
									const auto name = boost::trim_copy(field.second.data(), std::locale::classic());
									if (name == "hkbBehaviorGraph") *kind = HavokKind::behavior;
									if (name == "hkbCharacterData") *kind = HavokKind::character;
								}
							}
						}
					}
					return root;
				}
			}
		}
		throw std::runtime_error("Missing Behavior root object");
	}

	void ConnectBehavior(const std::string& source, const std::string& root, bool edited)
	{
		auto node = edited ? editedBehavior["#9" + root.substr(1)] : originalBehavior[root];
		if (!node)
		{
			throw std::runtime_error("Missing Behavior root node");
		}
		node->connect(source, "root=", 0, edited, nullptr);
	}

	void CompareNode(const std::string& id, const std::shared_ptr<hkbobject>& edited)
	{
		auto original = originalBehavior[id];
		if (original)
		{
			original->match(edited);
		}
		else
		{
			edited->newNode();
		}
	}

	void GenerateBehavior(PatchInput& original, PatchInput& edited,
		const std::string& originalRoot, const std::string& editedRoot,
		std::vector<std::string>* priorityNodes)
	{
		AddBehavior(targetfilename, original.lines, false);
		AddBehavior(targetfilenameedited, edited.lines, true);
		if (Error)
		{
			return;
		}
		if (priorityNodes)
		{
			const auto root = std::dynamic_pointer_cast<hkrootlevelcontainer>(originalBehavior[originalRoot]);
			if (root && !root->namedVariants.empty())
			{
				const auto graph = std::dynamic_pointer_cast<hkbbehaviorgraph>(root->namedVariants.front().variant);
				if (graph && graph->data)
				{
					const auto& data = graph->data;
					priorityNodes->push_back(data->ID);
					if (data->stringData) priorityNodes->push_back(data->stringData->ID);
					if (data->variableInitialValues) priorityNodes->push_back(data->variableInitialValues->ID);
				}
			}
		}

		num_thread = (std::numeric_limits<unsigned int>::max)();
		ConnectBehavior(targetfilename, originalRoot, false);
		idcount.clear();
		IsExist.clear();
		elements.clear();
		exchangeID.clear();
		referencingIDs.clear();
		if (Error)
		{
			return;
		}
		ConnectBehavior(targetfilenameedited, editedRoot, true);
		if (Error)
		{
			return;
		}

		for (const auto& node : editedBehavior)
		{
			if (node.second && !originalBehavior[node.first])
			{
				NodeIDCheck(node.second->ID);
			}
		}
		for (const auto& node : hkbbehaviorgraphstringdataList_E)
		{
			CompareNode(node.first, node.second);
		}
		for (const auto& node : hkbcharacterstringdataList_E)
		{
			CompareNode(node.first, node.second);
		}
		for (const auto& node : editedBehavior)
		{
			if (node.second && node.second->getClassCode() != "b" && node.second->getClassCode() != "cc")
			{
				CompareNode(node.first, node.second);
			}
			if (Error)
			{
				return;
			}
		}
	}

	void CheckDestination(const fs::path& path)
	{
		const auto attributes = GetFileAttributesW(path.c_str());
		if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
		{
			throw std::runtime_error("Patch output contains a reparse point");
		}
	}

	struct PatchFile
	{
		fs::path source;
		fs::path destination;
		fs::path backup;
	};

	void PublishPatches(PatchWorkspace& workspace, const fs::path& source, const fs::path& output,
		const fs::path& original, const fs::path& edited)
	{
		std::vector<PatchFile> files;
		for (const auto& entry : fs::recursive_directory_iterator(source))
		{
			if (!fs::is_regular_file(entry))
			{
				continue;
			}

			const auto relative = entry.path().lexically_relative(source);
			auto parent = output;
			for (const auto& part : relative.parent_path())
			{
				parent /= part;
				CheckDestination(parent);
				fs::create_directory(parent);
			}
			const auto destination = output / relative;
			CheckDestination(destination);
			PatchFile file{entry.path(), destination, {}};
			if (fs::exists(destination))
			{
				if (!fs::is_regular_file(destination) || fs::equivalent(destination, original)
					|| fs::equivalent(destination, edited))
				{
					throw std::runtime_error("Patch output collides with an input or directory");
				}
				file.backup = workspace.directory / std::to_wstring(files.size());
				fs::copy_file(destination, file.backup);
			}
			files.push_back(std::move(file));
		}

		size_t installed = 0;
		try
		{
			for (const auto& file : files)
			{
				if (!MoveFileExW(file.source.c_str(), file.destination.c_str(), MOVEFILE_REPLACE_EXISTING))
				{
					throw std::runtime_error("Unable to publish patch file");
				}
				++installed;
			}
		}
		catch (...)
		{
			while (installed > 0)
			{
				const auto& file = files[--installed];
				const BOOL restored = file.backup.empty()
					? DeleteFileW(file.destination.c_str())
					: MoveFileExW(file.backup.c_str(), file.destination.c_str(), MOVEFILE_REPLACE_EXISTING);
				workspace.keepBackups = workspace.keepBackups || !restored;
			}
			throw;
		}
	}

	void PublishPandoraPatch(PatchWorkspace& workspace, const fs::path& nemesisSource,
		const fs::path& output, const fs::path& filename,
		const fs::path& original, const fs::path& edited, const std::vector<std::string>& priorityNodes)
	{
		std::vector<fs::path> paths;
		for (const auto& entry : fs::directory_iterator(nemesisSource))
		{
			if (fs::is_regular_file(entry) && entry.path().extension() == L".txt")
			{
				paths.push_back(entry.path());
			}
		}
		std::sort(paths.begin(), paths.end());
		std::vector<vecstr> nodes;
		for (const auto& path : paths)
		{
			nodes.push_back(ReadInput(path).lines);
		}

		const auto source = workspace.directory / L"pandora";
		fs::create_directory(source);
		fs::ofstream xml;
		xml.exceptions(std::ios::badbit | std::ios::failbit);
		xml.open(source / filename, std::ios::binary);
		WritePandoraPatch(xml, modcode, nodes, priorityNodes);
		xml.close();
		PublishPatches(workspace, source, output, original, edited);
	}
}

static bool GeneratePatch(const char* modCode, const char* originalFile, const char* editedFile,
	const char* outputPath, bool pandora, const char* projectName)
{
	lastError[0] = '\0';
	if (!modCode || !originalFile || !editedFile || !outputPath
		|| !*modCode || !*originalFile || !*editedFile || !*outputPath)
	{
		return Fail("modCode, originalFile, editedFile and outputPath must all be non-empty");
	}
	if (pandora && (!projectName || !*projectName))
	{
		return Fail("projectName must be non-empty");
	}

	const char* phase = "Preparing patch inputs";
	try
	{
		const std::lock_guard<std::mutex> lock(patchMutex);
		const PatchState state;
		modcode = NormalizeModCode(modCode);
		const auto originalPath = fs::absolute(PathFromUtf8(originalFile));
		const auto editedPath = fs::absolute(PathFromUtf8(editedFile));
		const auto requestedOutput = fs::absolute(PathFromUtf8(outputPath));
		const auto explicitFile = pandora &&
			boost::iequals(requestedOutput.extension().native(), L".xml") && !fs::is_directory(requestedOutput);
		const auto output = explicitFile ? requestedOutput.parent_path() : requestedOutput;
		if (!fs::is_regular_file(originalPath))
		{
			return Fail("Original input is missing or is not a regular file", originalFile);
		}
		if (!fs::is_regular_file(editedPath))
		{
			return Fail("Edited input is missing or is not a regular file", editedFile);
		}

		phase = "Preparing patch output directory";
		fs::create_directories(output);
		PatchWorkspace workspace(output);
		phase = "Loading original input";
		auto original = LoadInput(originalPath, workspace.directory / L"original.hkx");
		if (original.type == InputType::unknown)
		{
			return Fail("Unsupported original input format", originalFile);
		}
		phase = "Loading edited input";
		auto edited = LoadInput(editedPath, workspace.directory / L"edited.hkx");
		if (edited.type == InputType::unknown)
		{
			return Fail("Unsupported edited input format", editedFile);
		}
		if (original.type != edited.type)
		{
			return Fail("Original and edited inputs have different formats");
		}
		if (pandora && original.type != InputType::behavior)
		{
			return Fail("Pandora patches require Havok Behavior or Character inputs");
		}
		phase = "Comparing patch inputs";
		const bool identical = original.lines == edited.lines;
		std::string originalRoot;
		std::string editedRoot;
		fs::path filename;
		if (original.type == InputType::behavior)
		{
			HavokKind originalKind = HavokKind::unknown;
			HavokKind editedKind = HavokKind::unknown;
			originalRoot = ReadBehaviorRoot(original.lines, pandora ? &originalKind : nullptr);
			editedRoot = identical ? originalRoot : ReadBehaviorRoot(edited.lines, pandora ? &editedKind : nullptr);
			if (pandora)
			{
				if (originalKind == HavokKind::unknown || (!identical && originalKind != editedKind))
				{
					return Fail("Expected matching Behavior or Character inputs");
				}
				const auto project = PathFromUtf8(projectName);
				if (project != project.filename() || project.native().find_first_of(L"~<>:\"|?*") != std::wstring::npos
					|| project.native().back() == L'.' || project.native().back() == L' ')
				{
					return Fail("Invalid Pandora project name");
				}
				filename = explicitFile ? requestedOutput.filename() :
					originalKind == HavokKind::character ? fs::path(project.native() + L"_character.xml") :
					fs::path(project.native() + L"~" + originalPath.stem().native() + L".xml");
			}
		}
		if (identical && !pandora)
		{
			return true;
		}

		targetfilename = originalFile;
		targetfilenameedited = editedFile;
		shortFileName = "behavior";
		patchWorkspace = workspace.directory / L"patches";
		const auto patchRoot = "mod/" + modcode + "/";
		const auto folder = original.type == InputType::behavior ? shortFileName
			: original.type == InputType::animData ? "animationdatasinglefile" : "animationsetdatasinglefile";
		const auto source = PatchPath(patchRoot + folder);
		fs::create_directories(source);

		std::vector<std::string> priorityNodes;
		switch (original.type)
		{
		case InputType::behavior:
			if (!identical) GenerateBehavior(original, edited, originalRoot, editedRoot,
				pandora ? &priorityNodes : nullptr);
			break;
		case InputType::animData:
			AddAnimData(targetfilename, original.lines, false);
			if (!Error) AddAnimData(targetfilenameedited, edited.lines, true);
			if (!Error) animDataProcess();
			break;
		case InputType::animSetData:
			AddAnimSetData(targetfilename, original.lines, false);
			if (!Error) AddAnimSetData(targetfilenameedited, edited.lines, true);
			if (!Error) animSetDataProcess();
			break;
		default:
			return Fail("Unsupported input format");
		}
		if (Error)
		{
			return Fail("Patch generation failed", PatchErrorMessage().c_str());
		}

		if (pandora)
		{
			phase = "Writing Pandora XML patch";
			PublishPandoraPatch(workspace, source, output, filename, originalPath, editedPath, priorityNodes);
		}
		else
		{
			phase = "Publishing patch files";
			PublishPatches(workspace, source, output, originalPath, editedPath);
		}
		return true;
	}
	catch (const std::exception& error)
	{
		Fail(phase, error.what());
		OutputDebugStringA(lastError);
		return false;
	}
	catch (...)
	{
		return Fail(phase, "Unexpected internal error");
	}
}

extern "C" bool __cdecl GenerateBehaviorPatchFiles(
	const char* modCode, const char* originalFile, const char* editedFile, const char* outputPath)
{
	return GeneratePatch(modCode, originalFile, editedFile, outputPath, false, nullptr);
}

extern "C" bool __cdecl GeneratePandoraPatchFile(
	const char* modCode, const char* projectName, const char* originalFile,
	const char* editedFile, const char* outputPath)
{
	return GeneratePatch(modCode, originalFile, editedFile, outputPath, true, projectName);
}

extern "C" const char* __cdecl GetBehaviorPatchLastError(void)
{
	return lastError;
}
