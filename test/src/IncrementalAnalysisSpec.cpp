#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <Heimdall/Lexer.hpp>
#include <Heimdall/ParseTree.hpp>
#include <Heimdall/RuleEngine.hpp>
#include <Heimdall/SemanticAnalyzer.hpp>
#include <Heimdall/SemanticModel.hpp>
#include <Heimdall/TypeModel.hpp>

namespace
{

    void AssertDiagnosticsEqual(
        const std::vector<heimdall::Diagnostic>& actual,
        const std::vector<heimdall::Diagnostic>& expected)
    {
        ASSERT_EQ(actual.size(), expected.size());
        for (std::size_t i = 0; i < actual.size(); ++i)
        {
            EXPECT_EQ(actual[i].rule, expected[i].rule) << "index " << i;
            EXPECT_EQ(actual[i].severity, expected[i].severity) << "index " << i;
            EXPECT_EQ(actual[i].code, expected[i].code) << "index " << i;
            EXPECT_EQ(actual[i].message, expected[i].message) << "index " << i;
            EXPECT_EQ(actual[i].offset, expected[i].offset) << "index " << i;
            EXPECT_EQ(actual[i].length, expected[i].length) << "index " << i;
            EXPECT_EQ(actual[i].line, expected[i].line) << "index " << i;
            EXPECT_EQ(actual[i].column, expected[i].column) << "index " << i;
            EXPECT_EQ(actual[i].has_fix, expected[i].has_fix) << "index " << i;
            if (actual[i].has_fix && expected[i].has_fix)
            {
                EXPECT_EQ(actual[i].fix.offset, expected[i].fix.offset) << "index " << i;
                EXPECT_EQ(actual[i].fix.length, expected[i].fix.length) << "index " << i;
                EXPECT_EQ(actual[i].fix.replacement, expected[i].fix.replacement) << "index " << i;
            }
        }
    }

    TEST(IncrementalAnalysisSpec, MiddleFunctionEditMatchesFullAnalyzeAndShiftsSuffix)
    {
        const std::string before =
            "int* First()\n"
            "{\n"
            "\treturn NULL;\n"
            "}\n"
            "\n"
            "int* Middle()\n"
            "{\n"
            "\treturn nullptr;\n"
            "}\n"
            "\n"
            "int* Last()\n"
            "{\n"
            "\treturn NULL;\n"
            "}\n";

        const std::size_t editPos = before.find("nullptr");
        ASSERT_NE(editPos, std::string::npos);
        const std::string replacement = "NULL;\n\tint x = 0;\n\t(void)x;\n\treturn nullptr";
        std::string after = before;
        after.replace(editPos, 7, replacement);

        heimdall::RuleOptions options;
        options.null_macro = true;
        const heimdall::RuleEngine engine(options);
        heimdall::RuleDiagnosticCache cache;

        auto treeBefore = std::make_shared<heimdall::ParseTree>(
            heimdall::ParseTree::Parse(before, heimdall::ParserOptions {}));
        const auto diagBefore = engine.AnalyzeIncremental(*treeBefore, nullptr, cache);
        AssertDiagnosticsEqual(diagBefore, engine.Analyze(*treeBefore));

        const heimdall::ParseReuse reuse
        {
            treeBefore.get(), editPos, 7, replacement.size(), true
        };
        const auto treeAfter = std::make_shared<heimdall::ParseTree>(
            heimdall::ParseTree::Parse(after, heimdall::ParserOptions {}, {}, nullptr, &reuse));
        treeBefore->ReleaseSource();

        ASSERT_GE(treeAfter->Items().size(), 3U);
        EXPECT_NE(treeAfter->Items()[0].prev_item_index, ~std::uint32_t {0});
        EXPECT_NE(treeAfter->Items()[2].prev_item_index, ~std::uint32_t {0});

        const auto diagIncremental = engine.AnalyzeIncremental(*treeAfter, &reuse, cache);
        const auto diagFull = engine.Analyze(*treeAfter);
        AssertDiagnosticsEqual(diagIncremental, diagFull);
    }

    TEST(IncrementalAnalysisSpec, SameLineTrailingItemRecomputesExactColumn)
    {
        const std::string before = "int* A() { return nullptr; } int* B() { return NULL; }\n";
        const std::size_t editPos = before.find("nullptr");
        ASSERT_NE(editPos, std::string::npos);
        std::string after = before;
        after.replace(editPos, 7, "NULL");

        const heimdall::RuleEngine engine;
        heimdall::RuleDiagnosticCache cache;

        const auto treeBefore = heimdall::ParseTree::Parse(before, heimdall::ParserOptions {});
        (void) engine.AnalyzeIncremental(treeBefore, nullptr, cache);

        const heimdall::ParseReuse reuse
        {
            &treeBefore, editPos, 7, 4, true
        };
        const auto treeAfter = heimdall::ParseTree::Parse(
            after, heimdall::ParserOptions {}, {}, nullptr, &reuse);

        const auto diagIncremental = engine.AnalyzeIncremental(treeAfter, &reuse, cache);
        const auto diagFull = engine.Analyze(treeAfter);
        AssertDiagnosticsEqual(diagIncremental, diagFull);
    }

    TEST(IncrementalAnalysisSpec, CrossBoundarySuppressionInGapAndReleaseSource)
    {
        const std::string before =
            "void First() {}\n"
            "\n"
            "int* Second() { return NULL; }\n";

        const std::size_t gapPos = before.find("int* Second()");
        const std::string insert = "// heimdall-disable-next-line cpp/no-null\n";
        std::string after = before;
        after.insert(gapPos, insert);

        const heimdall::RuleEngine engine;
        heimdall::RuleDiagnosticCache cache;

        auto treeBefore = heimdall::ParseTree::Parse(before, heimdall::ParserOptions {});
        const auto diagBefore = engine.AnalyzeIncremental(treeBefore, nullptr, cache);
        EXPECT_EQ(diagBefore.size(), 1U);
        treeBefore.ReleaseSource();

        const heimdall::ParseReuse reuse
        {
            &treeBefore, gapPos, 0, insert.size(), true
        };
        const auto treeAfter = heimdall::ParseTree::Parse(
            after, heimdall::ParserOptions {}, {}, nullptr, &reuse);

        const auto diagIncremental = engine.AnalyzeIncremental(treeAfter, &reuse, cache);
        const auto diagFull = engine.Analyze(treeAfter);
        AssertDiagnosticsEqual(diagIncremental, diagFull);
        EXPECT_TRUE(diagIncremental.empty());
    }

    TEST(IncrementalAnalysisSpec, TrailingWhitespaceInGapMatchesFullAnalyze)
    {
        const std::string before =
            "void A() {}\n"
            "\n"
            "void B() {}\n";
        const std::size_t gapPos = before.find("\n\n") + 1;
        std::string after = before;
        after.insert(gapPos, "   ");

        const heimdall::RuleEngine engine;
        heimdall::RuleDiagnosticCache cache;

        const auto treeBefore = heimdall::ParseTree::Parse(before, heimdall::ParserOptions {});
        (void) engine.AnalyzeIncremental(treeBefore, nullptr, cache);

        const heimdall::ParseReuse reuse
        {
            &treeBefore, gapPos, 0, 3, true
        };
        const auto treeAfter = heimdall::ParseTree::Parse(
            after, heimdall::ParserOptions {}, {}, nullptr, &reuse);

        const auto diagIncremental = engine.AnalyzeIncremental(treeAfter, &reuse, cache);
        const auto diagFull = engine.Analyze(treeAfter);
        AssertDiagnosticsEqual(diagIncremental, diagFull);
        EXPECT_EQ(diagIncremental.size(), 1U);
    }

    TEST(IncrementalAnalysisSpec, PrebuiltModelOverloadMatchesColdGccWarnings)
    {
        const std::string source =
            "enum class Color { Red };\n"
            "enum class Shape { Circle };\n"
            "int Test(int a)\n"
            "{\n"
            "\tColor c = Color::Red;\n"
            "\tShape s = Shape::Circle;\n"
            "\treturn static_cast<int>(c) == static_cast<int>(s) ? 1 : 0;\n"
            "}\n";

        heimdall::ParserOptions options;
        options.gccWarningContext = true;
        options.warnEnumCompare = true;
        options.warnUninitialized = true;

        const auto tree = heimdall::ParseTree::Parse(source, options);
        const auto model = heimdall::Binder::Bind(tree);
        const auto types = heimdall::Typer::Type(model);

        const heimdall::SemanticAnalyzer analyzer;
        const auto cold = analyzer.AnalyzeGccUnusedVariableWarnings(tree, nullptr, options);
        const auto warm = analyzer.AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options, &model, &types);

        ASSERT_EQ(warm.size(), cold.size());
        for (std::size_t i = 0; i < cold.size(); ++i)
        {
            EXPECT_EQ(warm[i].code, cold[i].code);
            EXPECT_EQ(warm[i].offset, cold[i].offset);
            EXPECT_EQ(warm[i].message, cold[i].message);
        }
    }

} // namespace
