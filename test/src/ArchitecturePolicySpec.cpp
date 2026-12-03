#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace
{
    namespace fs = std::filesystem;
    std::string Read(const fs::path& path)
    {
        std::ifstream input(path);
        std::ostringstream output;
        output << input.rdbuf();
        return output.str();
    }

    std::vector<std::string> Headers(const fs::path& directory)
    {
        std::vector<std::string> result;
        for (const auto& entry : fs::directory_iterator(directory))
        {
            if (entry.path().extension() == ".hpp")
            {
                result.push_back(entry.path().filename().string());
            }
        }

        return result;
    }

    std::vector<std::string> HeimdallDependencies(
        const fs::path& cmakeFile,
        std::string_view target)
    {
        const auto contents = Read(cmakeFile);
        const std::regex linkExpression(
            "target_link_libraries\\s*\\(\\s*" + std::string(target) + "\\s+([^)]*)\\)");
        const std::regex dependencyExpression("heimdall::([A-Za-z0-9_-]+)");
        std::vector<std::string> dependencies;
        for (std::sregex_iterator block(contents.begin(), contents.end(), linkExpression), end;
            block != end; ++block)
        {
            const std::string body = (*block)[1].str();
            for (std::sregex_iterator dependency(body.begin(), body.end(), dependencyExpression),
                dependencyEnd;
                dependency != dependencyEnd; ++dependency)
            {
                dependencies.push_back((*dependency)[1].str());
            }
        }

        std::ranges::sort(dependencies);
        return dependencies;
    }

    void NoIncludes(const fs::path& directory, const std::vector<std::string>& forbidden)
    {
        for (const auto& entry : fs::recursive_directory_iterator(directory))
        {
            if (entry.path().extension() != ".cpp" && entry.path().extension() != ".hpp")
            {
                continue;
            }

            std::istringstream code(Read(entry.path()));
            std::string line;
            while (std::getline(code, line))
            {
                const auto first = line.find_first_not_of(" \t");
                if (first == std::string::npos || line.compare(first, 8, "#include") != 0)
                {
                    continue;
                }

                for (const auto& header : forbidden)
                {
                    EXPECT_EQ(line.find("Heimdall/" + header), std::string::npos)
                    << entry.path() << ": " << line;
                }
            }
        }
    }

    TEST(ArchitecturePolicy, CoreAndSemanticDoNotDependOnAnalysis)
    {
        const fs::path root(HEIMDALL_SOURCE_DIR);
        const auto analysis = Headers(root / "analysis/include/Heimdall");
        NoIncludes(root / "core", analysis);
        NoIncludes(root / "semantic", analysis);
        NoIncludes(root / "core", Headers(root / "semantic/include/Heimdall"));
        const auto refactor = Headers(root / "refactor/include/Heimdall");
        NoIncludes(root / "core", refactor);
        NoIncludes(root / "semantic", refactor);
        NoIncludes(root / "analysis", refactor);
    }

    TEST(ArchitecturePolicy, CoreAndSemanticDoNotDependOnTheCrossFileIndex)
    {
        const fs::path root(HEIMDALL_SOURCE_DIR);
        const auto index = Headers(root / "index/include/Heimdall");
        NoIncludes(root / "core", index);
        NoIncludes(root / "semantic", index);
    }

    TEST(ArchitecturePolicy, PublicPluginApiDoesNotExposeInternalRepresentations)
    {
        const auto api =
            Read(fs::path(HEIMDALL_SOURCE_DIR) / "analysis/include/Heimdall/PluginApi.hpp");
        EXPECT_EQ(api.find("#include <Heimdall/ParseTree"), std::string::npos);
        EXPECT_EQ(api.find("#include <Heimdall/SemanticModel"), std::string::npos);
        EXPECT_EQ(api.find("#include <Heimdall/TypeModel"), std::string::npos);
        EXPECT_EQ(api.find("#include <Heimdall/AnalysisContext"), std::string::npos);
        EXPECT_EQ(api.find("simdjson.h"), std::string::npos);
    }

    TEST(ArchitecturePolicy, TargetDependenciesMatchTheModuleDag)
    {
        const fs::path root(HEIMDALL_SOURCE_DIR);
        const std::vector<std::tuple<fs::path, std::string, std::vector<std::string>>> targets {
            {"core/CMakeLists.txt", "heimdall_core", {}},
            {"semantic/CMakeLists.txt", "heimdall_semantic", {"core"}},
            {"index/CMakeLists.txt", "heimdall_index", {"semantic"}},
            {"analysis/CMakeLists.txt", "heimdall_analysis", {"semantic"}},
            {"refactor/CMakeLists.txt", "heimdall_refactor", {"analysis", "index"}},
            {"config/CMakeLists.txt", "heimdall_config", {"core"}},
            {"profiling/CMakeLists.txt", "heimdall_profiling", {"core"}},
            {"src/CMakeLists.txt", "heimdall_cli", {"analysis", "config", "profiling"}},
            {"lsp/CMakeLists.txt", "heimdall_lsp", {"config", "index", "profiling", "refactor"}},
            {"src/CMakeLists.txt", "heimdall", {"cli"}},
            {"lsp/CMakeLists.txt", "heimdall-lsp", {"lsp"}},
        };

        for (const auto& [cmakeFile, target, expected] : targets)
        {
            EXPECT_EQ(HeimdallDependencies(root / cmakeFile, target), expected) << target;
        }
    }
} // namespace
