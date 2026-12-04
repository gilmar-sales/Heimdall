#include <gtest/gtest.h>

#include <Heimdall/CompileDatabase.hpp>
#include <Heimdall/SemanticAnalyzer.hpp>

TEST(SemanticAnalyzerSpec, UsesLocalTypeNamesToResolveAsteriskAmbiguity)
{
    constexpr std::string_view source = "struct A {};\nusing Alias = A;\n";
    const heimdall::SemanticAnalyzer analyzer;
    const auto types = analyzer.CollectTypeNames(source);
    EXPECT_EQ(analyzer.ClassifyAsteriskStatement("A * b;", types),
              heimdall::AsteriskMeaning::Declaration);
    EXPECT_EQ(analyzer.ClassifyAsteriskStatement("unknown * b;", types),
              heimdall::AsteriskMeaning::Ambiguous);
    EXPECT_EQ(analyzer.ClassifyAsteriskStatement("value * result;", types, {"value"}),
              heimdall::AsteriskMeaning::Multiplication);
    EXPECT_EQ(analyzer.ClassifyAsteriskStatement("int * b;", types),
              heimdall::AsteriskMeaning::Declaration);
}

TEST(SemanticAnalyzerSpec, FindsUnusedSimpleLocalsOnlyInsideFunctionBodies)
{
    constexpr std::string_view source =
        "int global_value;\n"
        "struct Holder { int field; };\n"
        "void f() {\n"
        "  int unused = 1;\n"
        "  int used = 2;\n"
        "  consume(used);\n"
        "}\n";
    const heimdall::SemanticAnalyzer analyzer;
    const auto diagnostics = analyzer.AnalyzeUnusedLocals(source);
    ASSERT_EQ(diagnostics.size(), 1);
    EXPECT_EQ(diagnostics[0].code, "semantic/no-unused-local");
    EXPECT_EQ(diagnostics[0].message, "local variable 'unused' is never used");
    EXPECT_EQ(diagnostics[0].line, 4);
}

TEST(SemanticAnalyzerSpec, HonorsConditionalBranchesAndCompileCommandDefines)
{
    constexpr std::string_view source =
        "#ifdef FEATURE\n"
        "void enabled() { int active_unused; }\n"
        "#else\n"
        "void disabled() { int inactive_unused; }\n"
        "#endif\n";
    heimdall::CompileCommand command;
    command.defines.emplace("FEATURE", "1");
    const auto diagnostics = heimdall::SemanticAnalyzer().AnalyzeUnusedLocals(source, &command);
    ASSERT_EQ(diagnostics.size(), 1);
    EXPECT_EQ(diagnostics[0].message, "local variable 'active_unused' is never used");
}

TEST(SemanticAnalyzerSpec, GccUnusedVariableWarningFollowsWarningOptions)
{
    constexpr std::string_view source = "void f() { int unused = 1; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto wall = analyze({"-Wall"});

    ASSERT_EQ(wall.size(), 1U);
    EXPECT_EQ(wall[0].message, "unused variable 'unused' [-Wunused-variable]");
    EXPECT_EQ(wall[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);

    EXPECT_TRUE(analyze({"-Wextra"}).empty());
    EXPECT_TRUE(analyze({"-Wall", "-Wno-unused-variable"}).empty());
    EXPECT_TRUE(analyze({"-Wall", "-Wno-unused"}).empty());

    const auto error = analyze({"-Werror=unused-variable"});

    ASSERT_EQ(error.size(), 1U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message, "unused variable 'unused' [-Werror=unused-variable]");
}

TEST(SemanticAnalyzerSpec, GccUnusedParameterWarningFollowsWarningOptions)
{
    constexpr std::string_view source = "void f(int unused, int used) { (void) used; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    EXPECT_TRUE(analyze({"-Wall"}).empty());
    EXPECT_TRUE(analyze({"-Wextra"}).empty());

    const auto wallExtra = analyze({"-Wall", "-Wextra"});

    ASSERT_EQ(wallExtra.size(), 1U);
    EXPECT_EQ(wallExtra[0].message, "unused parameter 'unused' [-Wunused-parameter]");

    const auto explicitWarning = analyze({"-Wunused-parameter"});

    ASSERT_EQ(explicitWarning.size(), 1U);
    EXPECT_EQ(explicitWarning[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
    EXPECT_TRUE(analyze({"-Wall", "-Wextra", "-Wno-unused-parameter"}).empty());

    const auto error = analyze({"-Werror=unused-parameter"});

    ASSERT_EQ(error.size(), 1U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message, "unused parameter 'unused' [-Werror=unused-parameter]");
}

TEST(SemanticAnalyzerSpec, GccUnusedButSetWarningsFollowWarningLevels)
{
    constexpr std::string_view source =
        "void f(int parameter) {\n"
        "  int assigned = 0;\n"
        "  assigned = 1;\n"
        "  int incremented = 0;\n"
        "  ++incremented;\n"
        "  int compounded = 0;\n"
        "  compounded += 2;\n"
        "  int read = 0;\n"
        "  read = 2;\n"
        "  consume(read);\n"
        "  parameter = 3;\n"
        "}\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 3U);
    EXPECT_EQ(wall[0].message,
              "variable 'assigned' set but not used [-Wunused-but-set-variable=]");
    EXPECT_EQ(wall[1].message,
              "variable 'incremented' set but not used [-Wunused-but-set-variable=]");
    EXPECT_EQ(wall[2].message,
              "variable 'compounded' set but not used [-Wunused-but-set-variable=]");

    const auto wallExtra = analyze({"-Wall", "-Wextra"});
    ASSERT_EQ(wallExtra.size(), 4U);
    EXPECT_TRUE(std::ranges::any_of(wallExtra,[](const auto& diagnostic)
        {
            return diagnostic.message ==
            "parameter 'parameter' set but not used [-Wunused-but-set-parameter=]";
        }));

    const auto levelOne = analyze({"-Wunused-but-set-variable=1"});
    ASSERT_EQ(levelOne.size(), 1U);
    EXPECT_EQ(levelOne[0].message,
              "variable 'assigned' set but not used [-Wunused-but-set-variable=]");
    EXPECT_TRUE(analyze({"-Wunused-but-set-variable=0"}).empty());
    EXPECT_TRUE(analyze({"-Wunused-but-set-variable=2", "-Wno-unused-but-set-variable"})
        .empty());

    const auto levelTwo = analyze({"-Wunused-but-set-variable=2"});
    ASSERT_EQ(levelTwo.size(), 2U);
    EXPECT_EQ(levelTwo[1].message,
              "variable 'incremented' set but not used [-Wunused-but-set-variable=]");

    const auto levelThree = analyze({"-Wunused-but-set-variable=3"});
    ASSERT_EQ(levelThree.size(), 3U);
    const auto explicitError = analyze({"-Werror=unused-but-set-variable"});
    ASSERT_EQ(explicitError.size(), 3U);
    EXPECT_EQ(explicitError[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(explicitError[0].message,
              "variable 'assigned' set but not used [-Werror=unused-but-set-variable=]");

    const auto parameterError = analyze({"-Wunused-but-set-parameter",
            "-Werror=unused-but-set-parameter"});
    ASSERT_EQ(parameterError.size(), 1U);
    EXPECT_EQ(parameterError[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(parameterError[0].message,
              "parameter 'parameter' set but not used [-Werror=unused-but-set-parameter=]");
}

TEST(SemanticAnalyzerSpec, GccUnusedFunctionWarningOnlyReportsUnusedStaticDefinitions)
{
    constexpr std::string_view source =
        "static void unused() {}\n"
        "static void used() {}\n"
        "void caller() { used(); }\n"
        "void external() {}\n"
        "static inline void inline_unused() {}\n"
        "struct Holder { static void member_unused() {} };\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 1U);
    EXPECT_EQ(wall[0].message,
              "'void unused()' defined but not used [-Wunused-function]");

    EXPECT_TRUE(analyze({"-Wextra"}).empty());
    EXPECT_TRUE(analyze({"-Wall", "-Wno-unused-function"}).empty());
    EXPECT_TRUE(analyze({"-Wall", "-Wno-unused"}).empty());

    const auto explicitWarning = analyze({"-Wunused-function"});
    ASSERT_EQ(explicitWarning.size(), 1U);
    EXPECT_EQ(explicitWarning[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);

    const auto error = analyze({"-Werror=unused-function"});
    ASSERT_EQ(error.size(), 1U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message,
              "'void unused()' defined but not used [-Werror=unused-function]");
}

TEST(SemanticAnalyzerSpec, GccUnusedLabelWarningTracksGotoTargetsByFunction)
{
    constexpr std::string_view source =
        "void first() { unused: return; }\n"
        "void second() { used: goto used; }\n"
        "void third() { unused: return; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 2U);
    EXPECT_EQ(wall[0].message, "label 'unused' defined but not used [-Wunused-label]");
    EXPECT_EQ(wall[1].message, "label 'unused' defined but not used [-Wunused-label]");
    EXPECT_TRUE(analyze({"-Wextra"}).empty());
    EXPECT_TRUE(analyze({"-Wall", "-Wno-unused-label"}).empty());

    const auto error = analyze({"-Werror=unused-label"});
    ASSERT_EQ(error.size(), 2U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message,
              "label 'unused' defined but not used [-Werror=unused-label]");
}

TEST(SemanticAnalyzerSpec, GccUnusedLocalTypedefWarningTracksTypeUses)
{
    constexpr std::string_view source =
        "typedef int GlobalAlias;\n"
        "void f() {\n"
        "  typedef int LocalAlias;\n"
        "  typedef int UsedAlias;\n"
        "  UsedAlias value = 0;\n"
        "  (void)value;\n"
        "}\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 1U);
    EXPECT_EQ(wall[0].message,
              "typedef 'LocalAlias' locally defined but not used [-Wunused-local-typedefs]");

    EXPECT_TRUE(analyze({"-Wextra"}).empty());
    EXPECT_TRUE(analyze({"-Wall", "-Wno-unused-local-typedefs"}).empty());

    const auto explicitWarning = analyze({"-Wunused-local-typedefs"});
    ASSERT_EQ(explicitWarning.size(), 1U);
    EXPECT_EQ(explicitWarning[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);

    const auto error = analyze({"-Werror=unused-local-typedefs"});
    ASSERT_EQ(error.size(), 1U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message,
              "typedef 'LocalAlias' locally defined but not used [-Werror=unused-local-typedefs]");
}

TEST(SemanticAnalyzerSpec, GccUnusedValueWarningSkipsExpressionsWithSideEffects)
{
    constexpr std::string_view source =
        "void consume(int);\n"
        "void f(int value) {\n"
        "  value + 1;\n"
        "  42;\n"
        "  (value);\n"
        "  consume(value);\n"
        "  value = 3;\n"
        "  ++value;\n"
        "  (void)value;\n"
        "}\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 3U);
    for (const auto& diagnostic : wall)
    {
        EXPECT_EQ(diagnostic.message, "statement has no effect [-Wunused-value]");
        EXPECT_EQ(diagnostic.severity, heimdall::GrammarDiagnosticSeverity::Warning);
    }

    EXPECT_TRUE(analyze({"-Wextra"}).empty());
    EXPECT_TRUE(analyze({"-Wall", "-Wno-unused-value"}).empty());

    const auto explicitWarning = analyze({"-Wunused-value"});
    ASSERT_EQ(explicitWarning.size(), 3U);

    const auto error = analyze({"-Werror=unused-value"});
    ASSERT_EQ(error.size(), 3U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message, "statement has no effect [-Werror=unused-value]");
}

TEST(SemanticAnalyzerSpec, GccInitSelfWarningRequiresUninitializedAnalysis)
{
    constexpr std::string_view source =
        "void f() {\n"
        "  int self = self;\n"
        "  (void)self;\n"
        "}\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 1U);
    EXPECT_EQ(wall[0].message, "'self' is used uninitialized [-Wuninitialized]");
    EXPECT_EQ(wall[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);

    EXPECT_TRUE(analyze({"-Wextra"}).empty());
    EXPECT_TRUE(analyze({"-Winit-self"}).empty());
    EXPECT_TRUE(analyze({"-Wall", "-Wno-init-self"}).empty());

    const auto explicitWarning = analyze({"-Wuninitialized", "-Winit-self"});
    ASSERT_EQ(explicitWarning.size(), 1U);

    const auto error = analyze({"-Wall", "-Werror=uninitialized"});
    ASSERT_EQ(error.size(), 1U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message, "'self' is used uninitialized [-Werror=uninitialized]");
}

TEST(SemanticAnalyzerSpec, GccUninitializedWarningUsesDefiniteFlowState)
{
    constexpr std::string_view source =
        "int direct() { int value; return value; }\n"
        "int compound() { int value; value += 1; return value; }\n"
        "int increment() { int value; ++value; return value; }\n"
        "int assigned() { int value; value = 1; return value; }\n"
        "int conditional(bool set) { int value; if (set) value = 1; return value; }\n"
        "int merged(bool set) { int value; if (set) value = 1; else value = 2; return value; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 4U);
    for (std::size_t diagnostic = 0; diagnostic < 3; ++diagnostic)
    {
        EXPECT_EQ(wall[diagnostic].message, "'value' is used uninitialized [-Wuninitialized]");
    }

    EXPECT_EQ(wall[3].message, "'value' is used uninitialized [-Wmaybe-uninitialized]");

    EXPECT_TRUE(analyze({"-Wall", "-Wno-uninitialized"}).empty());
    const auto error = analyze({"-Werror=uninitialized"});
    ASSERT_EQ(error.size(), 4U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message, "'value' is used uninitialized [-Werror=uninitialized]");
}

TEST(SemanticAnalyzerSpec, GccMaybeUninitializedWarningUsesPathMergeState)
{
    constexpr std::string_view source =
        "int sink(int);\n"
        "int maybe(int value) { int result; switch (value) { case 1: result = 1; break; "
        "case 2: result = 4; break; case 3: result = 5; } return sink(result); }\n"
        "int definite() { int result; return sink(result); }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 2U);
    EXPECT_EQ(wall[0].message, "'result' is used uninitialized [-Wmaybe-uninitialized]");
    EXPECT_EQ(wall[1].message, "'result' is used uninitialized [-Wuninitialized]");

    const auto maybeError = analyze({"-Wall", "-Werror=maybe-uninitialized"});
    ASSERT_EQ(maybeError.size(), 2U);
    EXPECT_EQ(maybeError[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(maybeError[0].message,
              "'result' is used uninitialized [-Werror=maybe-uninitialized]");
}

TEST(SemanticAnalyzerSpec, GccCharSubscriptWarningOnlyMatchesPlainChar)
{
    constexpr std::string_view source =
        "int f(int* values, char index, signed char signedIndex, unsigned char unsignedIndex, "
        "wchar_t wideIndex, int intIndex) { return values[index] + values[signedIndex] + "
        "values[unsignedIndex] + values[wideIndex] + values[intIndex]; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    EXPECT_TRUE(analyze({}).empty());
    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 1U);
    EXPECT_EQ(wall[0].message, "array subscript has type 'char' [-Wchar-subscripts]");

    const auto error = analyze({"-Werror=char-subscripts"});
    ASSERT_EQ(error.size(), 1U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message,
              "array subscript has type 'char' [-Werror=char-subscripts]");
    EXPECT_TRUE(analyze({"-Wall", "-Wno-char-subscripts"}).empty());
}

TEST(SemanticAnalyzerSpec, GccSignCompareWarningHonorsIntegerPromotions)
{
    constexpr std::string_view source =
        "bool signedUnsigned(int signedValue, unsigned int unsignedValue) { "
        "return signedValue < unsignedValue; }\n"
        "bool promotedSmall(int signedValue, unsigned char smallValue) { "
        "return signedValue < smallValue; }\n"
        "bool sameSign(int left, int right) { return left < right; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    EXPECT_TRUE(analyze({}).empty());
    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 1U);
    EXPECT_EQ(wall[0].message,
              "comparison of integer expressions of different signedness: 'int' and 'unsigned int' "
        "[-Wsign-compare]");

    EXPECT_TRUE(analyze({"-Wall", "-Wno-sign-compare"}).empty());
    const auto error = analyze({"-Werror=sign-compare"});
    ASSERT_EQ(error.size(), 1U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message,
              "comparison of integer expressions of different signedness: 'int' and 'unsigned int' "
        "[-Werror=sign-compare]");
}

TEST(SemanticAnalyzerSpec, GccIntInBoolContextWarnsForMultiplicationAndSignedShift)
{
    constexpr std::string_view source =
        "int f(int left, int right) { if (left * right) return 1; "
        "if (left * right > 0) return 2; if (left && left * right) return 3; "
        "for (int index = 0; 1 << index; ++index) { if (index > 3) break; } return 0; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    EXPECT_TRUE(analyze({}).empty());
    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 3U);
    EXPECT_EQ(wall[0].message,
              "'*' in boolean context, suggest '&&' instead [-Wint-in-bool-context]");
    EXPECT_EQ(wall[1].message,
              "'*' in boolean context, suggest '&&' instead [-Wint-in-bool-context]");
    EXPECT_EQ(wall[2].message,
              "'<<' in boolean context, did you mean '<'? [-Wint-in-bool-context]");

    EXPECT_TRUE(analyze({"-Wall", "-Wno-int-in-bool-context"}).empty());
    const auto error = analyze({"-Werror=int-in-bool-context"});
    ASSERT_EQ(error.size(), 3U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error[0].message,
              "'*' in boolean context, suggest '&&' instead [-Werror=int-in-bool-context]");
}

TEST(SemanticAnalyzerSpec, GccBoolCompareWarnsWhenIntegerComparisonIsConstant)
{
    constexpr std::string_view source =
        "bool equalTwo(bool value) { return value == 2; }\n"
        "bool greaterOne(bool value) { return value > 1; }\n"
        "bool greaterNegativeOne(bool value) { return value > -1; }\n"
        "bool equalOne(bool value) { return value == 1; }\n"
        "bool notZero(bool value) { return value != 0; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    EXPECT_TRUE(analyze({}).empty());
    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 3U);
    EXPECT_NE(wall[0].message.find("constant '2'"), std::string::npos);
    EXPECT_NE(wall[1].message.find("constant '1'"), std::string::npos);
    EXPECT_NE(wall[2].message.find("constant '-1'"), std::string::npos);
    EXPECT_NE(wall[2].message.find("always true"), std::string::npos);
    EXPECT_TRUE(analyze({"-Wall", "-Wno-bool-compare"}).empty());

    const auto error = analyze({"-Werror=bool-compare"});
    ASSERT_EQ(error.size(), 3U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(SemanticAnalyzerSpec, GccEnumCompareWarnsForDifferentEnumTypesByDefault)
{
    constexpr std::string_view source =
        "enum First { firstValue };\n"
        "enum Second { secondValue };\n"
        "bool different(First left, Second right) { return left == right; }\n"
        "bool same(First left, First right) { return left == right; }\n"
        "bool integer(First left, int right) { return left == right; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto defaultWarnings = analyze({});
    ASSERT_EQ(defaultWarnings.size(), 1U);
    EXPECT_EQ(defaultWarnings[0].message,
              "comparison between 'enum First' and 'enum Second' [-Wenum-compare]");
    EXPECT_TRUE(analyze({"-Wno-enum-compare"}).empty());

    const auto error = analyze({"-Werror=enum-compare"});
    ASSERT_EQ(error.size(), 1U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(SemanticAnalyzerSpec, GccTautologicalCompareWarnsOnResolvedIntegerSelfComparisons)
{
    constexpr std::string_view source =
        "bool equal(int value, int other) { return value == value; }\n"
        "bool unequal(int value, int other) { return value != value; }\n"
        "bool distinct(int value, int other) { return value == other; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    EXPECT_TRUE(analyze({}).empty());
    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 2U);
    EXPECT_EQ(wall[0].message,
              "self-comparison always evaluates to true [-Wtautological-compare]");
    EXPECT_EQ(wall[1].message,
              "self-comparison always evaluates to false [-Wtautological-compare]");
    EXPECT_TRUE(analyze({"-Wall", "-Wno-tautological-compare"}).empty());

    const auto error = analyze({"-Werror=tautological-compare"});
    ASSERT_EQ(error.size(), 2U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(SemanticAnalyzerSpec, GccTautologicalCompareWarnsForImpossibleBitwiseComparisons)
{
    constexpr std::string_view source =
        "int maskedEqual(int value) { return (value & 16) == 10; }\n"
        "int maskedNotEqual(int value) { return (value & 16) != 10; }\n"
        "int includedZero(int value) { return (value | 16) == 0; }\n"
        "int possibleEqual(int value) { return (value & 16) == 16; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    const auto wall = analyze({"-Wall"});
    ASSERT_EQ(wall.size(), 3U);
    EXPECT_EQ(wall[0].message,
              "bitwise comparison always evaluates to false [-Wtautological-compare]");
    EXPECT_EQ(wall[1].message,
              "bitwise comparison always evaluates to true [-Wtautological-compare]");
    EXPECT_EQ(wall[2].message,
              "bitwise comparison always evaluates to false [-Wtautological-compare]");
}

TEST(SemanticAnalyzerSpec, GccTypeLimitsWarnsForUnsignedComparisonsAgainstZero)
{
    constexpr std::string_view source =
        "bool below(unsigned int value) { return value < 0; }\n"
        "bool atLeast(unsigned int value) { return value >= 0; }\n"
        "bool reversedBelow(unsigned int value) { return 0 > value; }\n"
        "bool reversedAtLeast(unsigned int value) { return 0 <= value; }\n"
        "bool smallBelow(unsigned char value) { return value < 0; }\n"
        "bool signedBelow(int value) { return value < 0; }\n"
        "bool equality(unsigned int value) { return value == 0; }\n"
        "bool smallAbove(unsigned char value) { return value > 255; }\n"
        "bool smallAtMost(unsigned char value) { return value <= 255; }\n"
        "bool signedCharAbove(signed char value) { return value > 127; }\n"
        "bool signedCharBelow(signed char value) { return value < -128; }\n"
        "bool signedCharAtLeast(signed char value) { return value >= -128; }\n"
        "bool shortAbove(short value) { return value > 32767; }\n"
        "bool unsignedShortAbove(unsigned short value) { return value > 65535; }\n"
        "bool intAbove(int value) { return value > 2147483647LL; }\n"
        "bool intBelow(int value) { return value < -2147483648LL; }\n"
        "bool intAtLeast(int value) { return value >= -2147483648LL; }\n"
        "bool longAbove(long value) { return value > 9223372036854775807LL; }\n"
        "bool longLongAtMost(long long value) { return value <= 9223372036854775807LL; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    EXPECT_TRUE(analyze({"-Wall"}).empty());
    const auto extra = analyze({"-Wextra"});
    ASSERT_EQ(extra.size(), 16U);
    EXPECT_EQ(extra[0].message,
              "comparison of unsigned expression in '<' is always false [-Wtype-limits]");
    EXPECT_EQ(extra[1].message,
              "comparison of unsigned expression in '>=' is always true [-Wtype-limits]");
    EXPECT_EQ(extra[2].message,
              "comparison of unsigned expression in '<' is always false [-Wtype-limits]");
    EXPECT_EQ(extra[3].message,
              "comparison of unsigned expression in '>=' is always true [-Wtype-limits]");
    EXPECT_EQ(extra[4].message,
              "comparison is always false due to limited range of data type [-Wtype-limits]");
    for (std::size_t index = 5; index < extra.size(); ++index)
    {
        EXPECT_NE(extra[index].message.find("due to limited range of data type [-Wtype-limits]"),
                  std::string::npos);
    }

    EXPECT_TRUE(analyze({"-Wextra", "-Wno-type-limits"}).empty());

    const auto error = analyze({"-Werror=type-limits"});
    ASSERT_EQ(error.size(), 16U);
    EXPECT_EQ(error[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    const auto warning = analyze({"-Werror=type-limits", "-Wno-error=type-limits"});
    ASSERT_EQ(warning.size(), 16U);
    EXPECT_EQ(warning[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
}

TEST(SemanticAnalyzerSpec, GccFloatEqualWarnsOnlyForFloatingEqualityComparisons)
{
    constexpr std::string_view source =
        "bool floatEqual(float left, float right) { return left == right; }\n"
        "bool doubleNotEqual(double left, double right) { return left != right; }\n"
        "bool mixed(long double left, int right) { return left == right; }\n"
        "bool ordered(float left, float right) { return left < right; }\n"
        "bool integerEqual(int left, int right) { return left == right; }\n";
    const auto analyze = [source](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        const auto tree = heimdall::ParseTree::Parse(source, options);
        return heimdall::SemanticAnalyzer().AnalyzeGccUnusedVariableWarnings(
            tree, nullptr, options);
    };

    EXPECT_TRUE(analyze({}).empty());
    const auto warnings = analyze({"-Wfloat-equal"});
    ASSERT_EQ(warnings.size(), 3U);
    EXPECT_EQ(warnings[0].message,
              "comparing floating-point with '==' or '!=' is unsafe [-Wfloat-equal]");
    EXPECT_TRUE(analyze({"-Wfloat-equal", "-Wno-float-equal"}).empty());

    const auto errors = analyze({"-Werror=float-equal"});
    ASSERT_EQ(errors.size(), 3U);
    EXPECT_EQ(errors[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    const auto warningsAfterNoError = analyze(
        {"-Werror=float-equal", "-Wno-error=float-equal"});
    ASSERT_EQ(warningsAfterNoError.size(), 3U);
    EXPECT_EQ(warningsAfterNoError[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
}
