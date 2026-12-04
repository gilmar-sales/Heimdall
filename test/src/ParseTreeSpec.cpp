#include <gtest/gtest.h>

#include <Heimdall/ParseTree.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace
{

    struct TestGrammarNode
    {
        heimdall::GrammarKind kind;
        std::uint32_t first_token;
        std::uint32_t token_count;
        std::uint32_t parent;
        std::uint32_t subtree_end;
    };

    std::vector<TestGrammarNode> TestNodes(const heimdall::ParseTree& tree)
    {
        const auto& soa = tree.NodesSoA();
        std::vector<TestGrammarNode> nodes;
        nodes.reserve(soa.size());
        for (std::size_t i = 0; i < soa.size(); ++i)
        {
            nodes.push_back({soa.Kind(i), soa.FirstToken(i), soa.TokenCount(i), soa.Parent(i),
                            soa.SubtreeEnd(i)});
        }

        return nodes;
    }

    std::size_t Count(const heimdall::ParseTree& tree, heimdall::GrammarKind kind)
    {
        std::size_t count = 0;
        for (const auto& node : TestNodes(tree))
        {
            count += node.kind == kind;
        }

        return count;
    }

} // namespace

TEST(ParseTreeSpec, DirectInitializationArgumentsAreNotFunctionParameters)
{
    const auto tree = heimdall::ParseTree::Parse(
        "struct Item { Item(int, void*); }; void F() { Item item(1, nullptr); }");

    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionSuffix), 2u);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ParameterDeclaration), 2u);
}

TEST(ParseTreeSpec, AmbiguousTypeArgumentsRemainFunctionDeclarations)
{
    const auto tree = heimdall::ParseTree::Parse(
        "struct Item {}; struct Other {}; void F() { Item function(Other); }");

    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionSuffix), 2u);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ParameterDeclaration), 1u);
}

TEST(ParseTreeSpec, ExpansionStatementsPreserveTheirDeclarationAndBody)
{
    constexpr std::string_view source =
        "template <typename T> void Each(T& value) {"
        "template for (constexpr auto member : Members<T>()) { Visit(value, member); }"
        "Done(); }";

    const auto tree = heimdall::ParseTree::Parse(source, heimdall::CppStandard::Cpp26);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::LoopStatement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclarationStatement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CallExpression), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CompoundStatement), 2);
}

TEST(ParseTreeSpec, ExpansionStatementsRequireCpp26)
{
    for (const auto standard :
        {
            heimdall::CppStandard::Cpp20, heimdall::CppStandard::Cpp23
    })
    {
        const auto tree = heimdall::ParseTree::Parse(
            "void Each() { template for (constexpr auto member : Members()) {} }", standard);

        EXPECT_FALSE(tree.Diagnostics().empty());
    }
}

TEST(ParseTreeSpec, ExpansionStatementsRequireAConstexprDeclaration)
{
    const auto tree = heimdall::ParseTree::Parse(
        "void Each() { template for (auto member : Members()) {} }", heimdall::CppStandard::Cpp26);

    EXPECT_FALSE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, ConstructorInitializersRequireADefinitionBody)
{
    const auto tree = heimdall::ParseTree::Parse("struct Test { Test() : value { 1 }; int value; };");

    EXPECT_FALSE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, CorpusSyntaxPrefixesKeepGrammarRangesBounded)
{
    constexpr std::string_view sources[] = {
        "void Each() { template for (constexpr auto member : Members()) { Use(member); } }",
        "struct Test { Test(int value) : first { value }, second { 0 } {} int first; int second; };",
        "template <int... Values> struct Test { static constexpr int a[sizeof...(Values)] = {Values...}; };",
        "template <typename T>\n#ifdef ATTRIBUTE\nstruct Test\n#else\nstruct Test\n#endif\n { int value; };",
        "void Test() { Check<void(...), void (*)(...)>(); }",
        "void Test() { static_assert(Equal<Types, Vector<char&, void*>>::value); }",
        "auto Test() { return typename decltype(value)::type{}; }",
        "template <char... Characters> constexpr auto operator \"\"_c();",
        "void Test() { decltype(value) copy(value); }",
        "void Test() { auto value = Make<(T::value < sizeof...(Ts)) ? sizeof...(Ts) : 0>{}; }",
    };

    for (const auto source : sources)
    {
        for (std::size_t length = 0; length <= source.size(); ++length)
        {
            SCOPED_TRACE(source.substr(0, length));

            const auto tree = heimdall::ParseTree::Parse(source.substr(0, length),
                heimdall::CppStandard::Cpp26);

            const auto& soa = tree.NodesSoA();
            for (std::size_t i = 0; i < soa.size(); ++i)
            {
                ASSERT_LE(soa.FirstToken(i), tree.Tokens().size());
                EXPECT_LE(soa.TokenCount(i), tree.Tokens().size() - soa.FirstToken(i));
                EXPECT_LT(soa.Parent(i), soa.size());
            }

            for (const auto& diagnostic : tree.Diagnostics())
            {
                EXPECT_LE(diagnostic.offset, length);
            }
        }
    }
}

TEST(ParseTreeSpec, ConstructorBracedInitializersDoNotBecomeFunctionBodies)
{
    constexpr std::string_view source =
        "struct Test { Test(int value) : first { value }, second { 0 } { Run(); }"
        "Test() : Test { 1 } {} int first; int second; };";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CompoundStatement), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::BitfieldSuffix), 0);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Declaration), 2);
}

TEST(ParseTreeSpec, ArrayPackInitializersAreNotFunctionDefinitions)
{
    constexpr std::string_view source =
        "template <int... Values> struct Test {"
        "static constexpr int values[sizeof...(Values) + 1] = {Values..., 0}; };";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 0);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ArraySuffix), 1);
}

TEST(ParseTreeSpec, ConditionalTemplateHeadersPreserveClassScope)
{
    constexpr std::string_view source =
        "template <typename T>\n#ifdef DECORATED\nstruct Test\n#else\nstruct Test\n#endif\n"
        "{ public: template <typename U> Test(U value) : storage(value) {} int storage; };";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RecordDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::AccessSpecifier), 1);
    const auto& soa = tree.NodesSoA();
    for (std::size_t i = 0; i < soa.size(); ++i)
    {
        if (soa.Kind(i) == heimdall::GrammarKind::AccessSpecifier)
        {
            EXPECT_EQ(soa.Kind(soa.Parent(i)), heimdall::GrammarKind::RecordDefinition);
        }
    }
}

TEST(ParseTreeSpec, DecltypeLocalCopiesRemainDeclarations)
{
    const auto tree = heimdall::ParseTree::Parse(
        "void Test() { auto value = Make(); decltype(value) copy(value); Use(copy); }");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclarationStatement), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ExpressionStatement), 1);
}

TEST(ParseTreeSpec, VariadicFunctionTypeArgumentsHaveFunctionSuffixes)
{
    const auto tree = heimdall::ParseTree::Parse(
        "void Test() { Check<void(...), void (*)(...), void(int, ...)>(); }");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionSuffix), 4);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TemplateArgument), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CallExpression), 1);
}

TEST(ParseTreeSpec, SharedTemplateClosersPreserveNestedReferenceArguments)
{
    const auto tree = heimdall::ParseTree::Parse(
        "void Test() { static_assert(Equal<Types, Vector<char&, void*>>::value); }");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TemplateIdExpression), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TemplateArgument), 4);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ErrorExpression), 0);
}

TEST(ParseTreeSpec, DependentDecltypeConstructionPreservesTheReturnExpression)
{
    const auto tree = heimdall::ParseTree::Parse(
        "auto Test() { return typename decltype(value)::type{}; }");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ReturnStatement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::MemberExpression), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ErrorExpression), 0);
}

TEST(ParseTreeSpec, LiteralOperatorSuffixIsPartOfTheDeclarator)
{
    const auto tree = heimdall::ParseTree::Parse(
        "template <char... Characters> constexpr auto operator \"\"_c();"
        "template <typename C, C... Characters> constexpr auto operator \"\" _s() {}"
        "int after;");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Declaration), 1);
}

TEST(ParseTreeSpec, ConditionalTemplateArgumentsAcceptSizeofPackExpressions)
{
    const auto tree = heimdall::ParseTree::Parse(
        "template <typename T, typename... Ts> void Test() {"
        "auto value = MakeSequence<(T::value < sizeof...(Ts)) ? sizeof...(Ts) - T::value : 0>{}; }");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ConditionalExpression), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TemplateArgument), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ErrorExpression), 0);
}

TEST(ParseTreeSpec, ParsesReferencePacksAndNestedTemplateExpansions)
{
    constexpr std::string_view source =
        "template <typename... Ts> void Test() {"
        "static_assert(Trait<Ts&...>::value);"
        "static_assert(Trait<Ts&&...>::value);"
        "Call<Wrapper<Ts>...>();"
        "auto value = Tuple<Ts&...>();"
        "}";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::StaticAssertDeclaration), 2);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::TemplateArgument), 5);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CallExpression), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ErrorExpression), 0);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TypeSpecifier), 5);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclaredName), 2);
}

TEST(ParseTreeSpec, ParsesExplicitDestructorCallsAsMemberCalls)
{
    constexpr std::string_view source =
        "template <typename T> void Destroy(T* value) {"
        "value->~T(); value[0].~T(); reinterpret_cast<T*>(value)->~T();"
        "}";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CallExpression), 4);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::MemberExpression), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ExpressionStatement), 3);
}

TEST(ParseTreeSpec, TemplatePackExpansionRequiresAPattern)
{
    const auto tree = heimdall::ParseTree::Parse("void Test() { Call<...>(); }");

    EXPECT_FALSE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ErrorExpression), 1);
}

TEST(ParseTreeSpec, TemplateReferenceArgumentsRequireAType)
{
    for (const auto source :
        {
            "void Test() { Call<&>(); }",
            "void Test() { Call<&&>(); }",
            "void Test() { Call<*>(); }"
    })
    {
        SCOPED_TRACE(source);

        const auto tree = heimdall::ParseTree::Parse(source);

        EXPECT_FALSE(tree.Diagnostics().empty());
        EXPECT_EQ(Count(tree, heimdall::GrammarKind::ErrorExpression), 1);
    }
}

TEST(ParseTreeSpec, AlternativeLogicalOperatorsPreserveLeadingConstraints)
{
    constexpr std::string_view source =
        "template <typename... Ts, typename F>"
        "requires (Component<Ts> and ...) and (Invocable<F, Entity, Ts&...> or Invocable<F, Ts&...>)"
        "void Add(Entity entity, Ts... components, F&& callback) {}";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RequiresClause), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ParameterDeclaration), 3);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::BinaryExpression), 2);
}

TEST(ParseTreeSpec, AlignedMemberInitializersAreNotFunctionBodies)
{
    constexpr std::string_view source =
        "struct Test {"
        "alignas(64) Atomic<int> first { 0 };"
        "alignas(64) Atomic<int> second = { 0 };"
        "[[maybe_unused]] alignas(int) int third { 0 };"
        "};";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 0);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 0);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Declaration), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::AttributeSpecifier), 4);
}

TEST(ParseTreeSpec, ParsesConstrainedClassForwardDeclarations)
{
    constexpr std::string_view source =
        "template <typename T> requires Concept<T> class Publisher;"
        "template <typename T> requires Other<T>::value struct Subscriber;";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TemplateDeclaration), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RequiresClause), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Declaration), 2);
}

TEST(ParseTreeSpec, TrailingRequiresExpressionDoesNotBecomeFunctionBody)
{
    constexpr std::string_view source =
        "template <typename T> void Test(T value)"
        "requires requires(T entry) { { entry.Check() } -> Concept<bool>; }"
        "{ value.Run(); }";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RequiresClause), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RequiresExpression), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Requirement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CallExpression), 2);
}

TEST(ParseTreeSpec, ConstrainedPlaceholdersKeepTheDeclaredName)
{
    constexpr std::string_view source =
        "Hashable auto x = 1;\n"
        "Hashable auto& rx = x;\n"
        "Hashable auto* p = nullptr;\n"
        "Hashable decltype(auto) z = x;\n"
        "void k(Hashable auto b) {}\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    std::vector<std::string_view> names;
    for (const auto& node : TestNodes(tree))
    {
        if (node.kind == heimdall::GrammarKind::DeclaredName)
        {
            names.push_back(tree.Text(tree.Tokens()[node.first_token]));
        }
    }

    // No stray `auto`: every declared entity keeps its own name.
    EXPECT_EQ(names,
              (std::vector<std::string_view> {"x", "rx", "p", "z", "k", "b"}));
}

TEST(ParseTreeSpec, RequiresClauseBeforeDefaultedDefinitionParses)
{
    constexpr std::string_view source =
        "template <typename T> struct S { S() requires C<T> = default; };";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RequiresClause), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 1);
}

TEST(ParseTreeSpec, ClassifiesRequirementKinds)
{
    constexpr std::string_view source =
        "template <typename T> concept C = requires (T a) { a + 1; typename T::inner; "
        "{ a.f() } -> Same<int>; requires C<T>; };";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    std::vector<heimdall::RequirementKind> kinds;
    for (std::size_t i = 0; i < tree.NodesSoA().size(); ++i)
    {
        if (tree.NodesSoA().Kind(i) == heimdall::GrammarKind::Requirement)
        {
            kinds.push_back(tree.RequirementKindOf(i));
        }
    }

    EXPECT_EQ(kinds,
              (std::vector<heimdall::RequirementKind> {heimdall::RequirementKind::Simple,
            heimdall::RequirementKind::Type, heimdall::RequirementKind::Compound,
            heimdall::RequirementKind::Nested}));
    EXPECT_EQ(tree.RequirementKindOf(0), heimdall::RequirementKind::Simple);
}

TEST(ParseTreeSpec, RequiresExpressionsParseLocalParameters)
{
    constexpr std::string_view source =
        "template <typename T> concept C = requires (T a, U&& u) { a + u; };";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ParameterDeclaration), 2);
    std::vector<std::string_view> names;
    for (const auto& node : TestNodes(tree))
    {
        if (node.kind == heimdall::GrammarKind::DeclaredName)
        {
            names.push_back(tree.Text(tree.Tokens()[node.first_token]));
        }
    }

    EXPECT_EQ(names, (std::vector<std::string_view> {"a", "u"}));
}

TEST(ParseTreeSpec, ParsesConstrainedTemplatesAndAbbreviatedForms)
{
    constexpr std::string_view source =
        "template <Hashable T> void f(T t) {}\n"
        "void g(Hashable auto x) {}\n"
        "template <typename T> void v(T t) requires true {}\n"
        "template <typename T> requires requires (T x) { x + x; } T add(T a, T b) "
        "{ return a + b; }\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TemplateDeclaration), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 4);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RequiresClause), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RequiresExpression), 1);
}

TEST(ParseTreeSpec, ParsesDependentTemplateMemberCalls)
{
    constexpr std::string_view source =
        "template <typename T> void Test(T* value) {"
        "if (!value->template Contains<int>()) value->template AddSingleton<int>();"
        "auto result = Builder().With<T>().template Build<App>();"
        "}";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TemplateIdExpression), 4);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::MemberExpression), 4);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CallExpression), 5);
}

TEST(ParseTreeSpec, StatementAttributesPreserveBranchesAndFollowingDeclarations)
{
    constexpr std::string_view source =
        "void Test() {"
        "if (auto it = Find(); it != End()) [[likely]] { return; }"
        "else [[unlikely]] { Run(); }"
        "auto write = Lock();"
        "}";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::IfStatement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CompoundStatement), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::AttributeSpecifier), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclarationStatement), 2);
}

TEST(ParseTreeSpec, ReflectionProbeStaticAssertionsAndTypeSpliceAreNotFunctions)
{
    const auto path = std::filesystem::path(HEIMDALL_SOURCE_DIR) / "test/src/ReflectionProbe.cpp";
    std::ifstream file(path);
    ASSERT_TRUE(file.is_open());
    const std::string source(
        (std::istreambuf_iterator<char>(file)),
        std::istreambuf_iterator<char>());
    heimdall::ParserOptions options;
    options.standard = heimdall::CppStandard::Cpp26;

    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::StaticAssertDeclaration), 7);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::SpliceExpression), 1);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::UnaryExpression), 7);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 1);
}

TEST(ParseTreeSpec, ReflectionMemberSplicesPreservePostfixExpressions)
{
    constexpr std::string_view source =
        "void Test() { object.[:member:] = 42; pointer->[:member:](); "
        "auto address = &[:member:]; auto value = array[[:index:]]; "
        "auto result = template [:function:]<int>(); auto global = ^^::; }";
    heimdall::ParserOptions options;
    options.standard = heimdall::CppStandard::Cpp26;

    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::SpliceExpression), 5);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::MemberExpression), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CallExpression), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::SubscriptExpression), 1);
}

TEST(ParseTreeSpec, ReflectionTypeTemplateAndNamespaceSplices)
{
    constexpr std::string_view source =
        "namespace Original {} namespace Alias = [: ^^Original :]; "
        "using Type = [: ^^int :]; typename [:type:] object; "
        "using Specialized = template [:primary:]<int>; "
        "struct Generated; consteval { define_aggregate(^^Generated, {data_member_spec(^^int)}); } "
        "void Test() { auto nested = [: [:reflection:] :]; auto global = ^^::; }";
    heimdall::ParserOptions options;
    options.standard = heimdall::CppStandard::Cpp26;

    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_GE(Count(tree, heimdall::GrammarKind::SpliceExpression), 6);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ConstevalBlock), 1);
}

TEST(ParseTreeSpec, ReflectionTypeOperandsConsumeCvPointersArraysAndDecltype)
{
    constexpr std::string_view source =
        "struct Sample {}; void Test() { Sample sample; "
        "auto pointer = ^^Sample*; auto qualified = ^^const Sample&; "
        "auto array = ^^Sample[3]; auto deduced = ^^decltype(sample); "
        "auto builtin = ^^unsigned long; }";
    heimdall::ParserOptions options;
    options.standard = heimdall::CppStandard::Cpp26;

    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::UnaryExpression), 5);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::BinaryExpression), 0);
}

TEST(ParseTreeSpec, ConstructorParametersUseFunctionSuffixWithoutLosingPointerReturnTypes)
{
    using heimdall::GrammarKind;
    const auto tree =
        heimdall::ParseTree::Parse("struct S { S(int a, int b, int c, int d); explicit S(int a, "
        "int b, int c, int d, int e) {} };", {});
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, GrammarKind::FunctionSuffix), 2);
    EXPECT_EQ(Count(tree, GrammarKind::ParameterDeclaration), 9);
    const auto pointer =
        heimdall::ParseTree::Parse("struct Widget {}; Widget (*factory)(int, int);", {});
    EXPECT_TRUE(pointer.Diagnostics().empty());
    EXPECT_EQ(Count(pointer, GrammarKind::FunctionSuffix), 1);
    EXPECT_EQ(Count(pointer, GrammarKind::ParameterDeclaration), 2);
    const auto& soa = pointer.NodesSoA();
    bool widget_type = false;
    for (std::size_t i = 0; i < soa.size(); ++i)
    {
        if (soa.Kind(i) == GrammarKind::TypeSpecifier &&
            pointer.Text(pointer.Tokens()[soa.FirstToken(i)]) == "Widget")
        {
            widget_type = true;
        }
    }

    EXPECT_TRUE(widget_type);
}

TEST(ParseTreeSpec, SnapshotRetainsAndSharesSourceAndTokensAcrossMoves)
{
    auto source = std::make_shared<const std::string>("int f() { return 2 + 3; }\n");
    auto tokens =
        std::make_shared<const std::vector<heimdall::Token>>(heimdall::Lexer(*source).Lex());
    const auto* data = tokens->data();
    const auto* text = source->data();
    auto parsed = heimdall::ParseTree::ParseSnapshot(source, {}, {}, tokens);
    EXPECT_EQ(parsed.Tokens().data(), data);
    EXPECT_EQ(parsed.Source().data(), text);
    source.reset();
    tokens.reset();
    auto moved = std::move(parsed);
    EXPECT_EQ(moved.Tokens().data(), data);
    EXPECT_EQ(moved.Source(), "int f() { return 2 + 3; }\n");
    EXPECT_TRUE(moved.Diagnostics().empty());
    EXPECT_EQ(moved.Text(moved.Tokens().front()), "int");
}

TEST(ParseTreeSpec, DirectChildRangeMatchesParentRelationshipsForEveryNode)
{
    // Expressions rewrite parents; nested templates, scopes and invalid input
    // exercise the actual ordering invariant rather than a synthetic SoA.
    const std::string_view cases[] = {
        "",
        "int x;",
        "namespace N { struct S { int x; void f(int a); }; int y; }",
        "int f() { int a = 1 + 2 * 3; if (a) { a = f() + 1; } else return 0; return a; }",
        "template<class T> T f(T t) { return t.x[0](1, 2) + T{}; }",
        "auto f = [](int x) { return x ? x + 1 : x * 2; };",
        "void broken( { int a; namespace N { int b; }",
    };
    for (const auto source : cases)
    {
        const auto tree = heimdall::ParseTree::Parse(source);
        const auto& soa = tree.NodesSoA();
        for (std::size_t node = 0; node < soa.size(); ++node)
        {
            std::vector<std::size_t> expected;
            for (std::size_t other = node + 1; other < soa.size(); ++other)
            {
                if (soa.Parent(other) == node)
                {
                    expected.push_back(other);
                }
            }

            std::vector<std::size_t> actual;
            for (auto child : tree.DirectChildren(node))
            {
                actual.push_back(child);
            }

            EXPECT_EQ(actual, expected) << source << " node " << node;
            EXPECT_EQ(tree.Children(node), expected);
        }

        EXPECT_TRUE(tree.Children(soa.size()).empty());
        EXPECT_EQ(tree.DirectChildren(soa.size()).begin(), tree.DirectChildren(soa.size()).end());
    }
}

TEST(ParseTreeSpec, ParsesTranslationUnitDefinitionsAndCompoundStatements)
{
    constexpr std::string_view source =
        "namespace demo {\n"
        "struct Item { int value; };\n"
        "int run(int x) { int y = x; if (y) return y; else return 0; }\n"
        "}\n";
    const auto tree = heimdall::ParseTree::Parse(source, heimdall::CppStandard::Cpp23);
    EXPECT_EQ(tree.Standard(), heimdall::CppStandard::Cpp23);
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::NamespaceDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RecordDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CompoundStatement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::IfStatement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ReturnStatement), 2);
}

TEST(ParseTreeSpec, SelectsConditionalBranchesUsingPredefinedCompileMacros)
{
    constexpr std::string_view source =
        "#if FEATURE\n"
        "int enabled() { return 1; }\n"
        "#else\n"
        "int disabled() { return 2; }\n"
        "#endif\n";
    heimdall::ParserOptions options;
    options.standard = heimdall::CppStandard::Cpp23;
    options.predefined_macros.emplace("FEATURE", "1");
    const auto tree = heimdall::ParseTree::Parse(source, options);
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(tree.Standard(), heimdall::CppStandard::Cpp23);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ReturnStatement), 1);
}

TEST(ParseTreeSpec, RecoversAtSemicolonAndContinuesParsing)
{
    constexpr std::string_view source = "int f() { int broken return 1; return 2; } int g;";
    const auto tree = heimdall::ParseTree::Parse(source);
    EXPECT_FALSE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Error), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ReturnStatement), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Declaration), 1);
}

TEST(ParseTreeSpec, ReportsUnclosedFunctionBodyAndKeepsPartialTree)
{
    const auto tree = heimdall::ParseTree::Parse("int f() { return 1;");
    EXPECT_FALSE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CompoundStatement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ReturnStatement), 1);
}

TEST(ParseTreeSpec, BuildsExpressionNodesForPrecedenceAndPostfixForms)
{
    const auto tree = heimdall::ParseTree::Parse("int f() { return call(value + 2 * other[0]); }");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ReturnStatement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CallExpression), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::SubscriptExpression), 1);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::BinaryExpression), 2);
}

TEST(ParseTreeSpec, ParsesParametersAndDeclaratorsWithInitializers)
{
    const auto tree = heimdall::ParseTree::Parse("int sum(int left, int right = 2) { int first = "
        "left, second{right}; return first + second; }");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ParameterDeclaration), 2);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::InitDeclarator), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclaredName), 5);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::BinaryExpression), 1);
}

TEST(ParseTreeSpec, KeepsTemplateArgumentCommasInsideParameterAndDeclaratorTypes)
{
    const auto tree = heimdall::ParseTree::Parse(
        "template<class T, class U> struct Pair {};\n"
        "Pair<int, long> combine(Pair<int, long> left, Pair<char, short> right) {\n"
        "  Pair<int, long> first{}, second{}; return first;\n"
        "}");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ParameterDeclaration), 2);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::InitDeclarator), 2);
}

TEST(ParseTreeSpec, ParsesLambdasAndCommonCompleteStatementForms)
{
    const auto tree = heimdall::ParseTree::Parse(
        "int f(int value) {\n"
        "  auto fn = [value](int x) { return value + x; };\n"
        "  for (int i = 0; i < value; ++i) { if (i) continue; }\n"
        "  do { --value; } while (value);\n"
        "  switch (value) { case 0: break; default: return fn(1); }\n"
        "  try { return fn(value); } catch (...) { return 0; }\n"
        "}");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::LambdaExpression), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DoStatement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CaseLabel), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TryStatement), 1);
}

TEST(ParseTreeSpec, KeepsPreprocessorDirectiveBodiesOpaque)
{
    constexpr std::string_view source =
        "#include <vector>\n"
        "#define DECLARE(name) int name() { return 1; }\n"
        "int value() {\n"
        "#if FEATURE\n"
        "  return 1;\n"
        "#else\n"
        "  return 2;\n"
        "#endif\n"
        "}\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::PreprocessorDirective), 5);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ReturnStatement), 1);
}

TEST(ParseTreeSpec, BackslashContinuationsStayInsideTheDirective)
{
    constexpr std::string_view source =
        "#define LIST(X) \\\n"
        "    X(A) X(B)\n"
        "enum class Tok : unsigned char\n"
        "{\n"
        "    None = 0,\n"
        "    LIST(A)\n"
        "};\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::PreprocessorDirective), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RecordDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Enumerator), 2);
}

TEST(ParseTreeSpec, UnclosedParenDoesNotSwallowOuterScopeCloser)
{
    constexpr std::string_view source =
        "namespace ns {\n"
        "void broken(\n"
        "}\n"
        "void later() {}\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::NamespaceDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
    bool saw_unclosed = false;
    for (const auto& diagnostic : tree.Diagnostics())
    {
        if (diagnostic.message == "unclosed delimiter")
        {
            saw_unclosed = true;
        }
    }

    EXPECT_TRUE(saw_unclosed);
}

TEST(ParseTreeSpec, MaintainsValidParentLinksAndContainedTokenRanges)
{
    constexpr std::string_view source =
        "template<class T, class U> struct Pair { T first; U second; };\n"
        "int f(Pair<int, long> p) { return p.first + p.second * 2; }\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    const auto nodes = TestNodes(tree);
    ASSERT_FALSE(nodes.empty());
    EXPECT_EQ(nodes[heimdall::ParseTree::RootNode].kind,
              heimdall::GrammarKind::TranslationUnit);
    for (std::size_t i = 1; i < nodes.size(); ++i)
    {
        const auto& node = nodes[i];
        ASSERT_LT(node.parent, nodes.size());
        const auto& parent = nodes[node.parent];
        EXPECT_LE(parent.first_token, node.first_token);
        EXPECT_LE(node.first_token + node.token_count, parent.first_token + parent.token_count);
    }
}

TEST(ParseTreeSpec, ParsesNestedTemplateIdsAsPostfixExpressionsNotComparisons)
{
    const auto tree = heimdall::ParseTree::Parse(
        "int f() { return choose<std::pair<int, long>, std::vector<char>>(make<int>(), value); }");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_GE(Count(tree, heimdall::GrammarKind::TemplateIdExpression), 3);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::TemplateArgument), 5);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CallExpression), 2);
}

TEST(ParseTreeSpec, ParsesTemplateSpecializationsAndExplicitInstantiations)
{
    using heimdall::GrammarKind;
    const auto tree = heimdall::ParseTree::Parse(
        "template<class T> struct Box {};\n"
        "template<class T> struct Box<T*> {};\n"
        "template<> struct Box<void> {};\n"
        "extern template class Box<int>;\n"
        "template class Box<long>;\n"
        "int after;\n");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, GrammarKind::TemplateDeclaration), 3);
    EXPECT_EQ(Count(tree, GrammarKind::RecordDefinition), 3);
    EXPECT_EQ(Count(tree, GrammarKind::Declaration), 3);
}

TEST(ParseTreeSpec, ParsesRepeatedTemplateHeadsAndNestedParameterDefaults)
{
    using heimdall::GrammarKind;
    const auto tree = heimdall::ParseTree::Parse(
        "template<class T> struct Outer { template<class U> struct Inner {}; };\n"
        "template<class T> template<class U> struct Outer<T>::Inner<U*> {};\n"
        "template<template<class> class C, class T = C<int>> struct Holder {};\n"
        "template<int N = (1 > 0)> struct Constant {};\n"
        "int after;\n");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, GrammarKind::TemplateDeclaration), 5);
    EXPECT_EQ(Count(tree, GrammarKind::RecordDefinition), 5);
    EXPECT_EQ(Count(tree, GrammarKind::Declaration), 1);
}

TEST(ParseTreeSpec, ParsesExportedModuleTemplatesAndParameterPacks)
{
    using heimdall::GrammarKind;
    const auto tree = heimdall::ParseTree::Parse(
        "export module sample;\n"
        "export template<class... Ts> struct Tuple {};\n"
        "export template<class T, int N = 3> using Array = T[N];\n"
        "export template<class T> T identity(T value) { return value; }\n"
        "int after;\n");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, GrammarKind::ModuleDeclaration), 1);
    EXPECT_EQ(Count(tree, GrammarKind::TemplateDeclaration), 3);
    EXPECT_EQ(Count(tree, GrammarKind::RecordDefinition), 1);
    EXPECT_EQ(Count(tree, GrammarKind::UsingDeclaration), 1);
    EXPECT_EQ(Count(tree, GrammarKind::FunctionDefinition), 1);
    EXPECT_EQ(Count(tree, GrammarKind::Declaration), 1);
}

TEST(ParseTreeSpec, ReportsUnclosedTemplateHeadWithoutConsumingLaterDeclarations)
{
    const auto tree = heimdall::ParseTree::Parse("template<class T\nint value; int after;");

    EXPECT_FALSE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Error), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Declaration), 1);
}

TEST(ParseTreeSpec, ReportsUndeclaredNameInMalformedTemplateHead)
{
    constexpr std::string_view source = "template <TValue>\n";
    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 1u);
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("TValue"));
    EXPECT_EQ(tree.Diagnostics()[0].message, "'TValue' has not been declared");
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Error), 1);

    const auto declaration = heimdall::ParseTree::Parse(
        "template <TValue>\nstruct Box {};\n");
    ASSERT_EQ(declaration.Diagnostics().size(), 1u);
    EXPECT_EQ(declaration.Diagnostics()[0].message, "'TValue' has not been declared");
}

TEST(ParseTreeSpec, ReportsSemicolonInsteadOfCommaInDesignatedInitializer)
{
    constexpr std::string_view source =
        "template<class T> struct Node { T value; };\n"
        "template<class T> void f(T value) { auto node = Node<T>{.value = value;}; }\n";
    const auto tree = heimdall::ParseTree::Parse(source);

    const auto error = std::ranges::find_if(tree.Diagnostics(),[](const auto& diagnostic)
        {
            return diagnostic.message == "expected '}' before ';' token [-Wtemplate-body]";
        });
    ASSERT_NE(error, tree.Diagnostics().end());
    EXPECT_EQ(error->offset, source.find("value;}") + std::string_view("value").size());
}

TEST(ParseTreeSpec, ParsesFoldExpressionsWithoutDiagnostics)
{
    using heimdall::GrammarKind;
    const auto tree = heimdall::ParseTree::Parse(
        "template<typename... Ts> int sum(Ts... args) { return (args + ...); }\n"
        "template<typename... Ts> bool all(Ts... args) { return (... && args); }\n"
        "template<typename... Ts> int sum_init(Ts... args) { return (args + ... + 0); }\n"
        "template<typename... Ts> void sink(Ts... args) { (args, ...); }\n"
        "int after;\n");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, GrammarKind::FunctionDefinition), 4);
    EXPECT_GE(Count(tree, GrammarKind::ParenthesizedExpression), 4);
}

TEST(ParseTreeSpec, ParsesCommaFoldOverImmediatelyInvokedLambda)
{
    using heimdall::GrammarKind;
    const auto tree = heimdall::ParseTree::Parse(
        "template<typename T> struct is_remove { static constexpr bool value = false; };\n"
        "struct Signature { template<typename T> void AddComponent(); };\n"
        "template<typename... Ts> Signature MakeSignatureFromComponents()\n"
        "{\n"
        "    Signature signature;\n"
        "    (([&] {\n"
        "         if constexpr (!is_remove<Ts>::value)\n"
        "             signature.AddComponent<Ts>();\n"
        "     }()),\n"
        "     ...);\n"
        "    return signature;\n"
        "}\n"
        "int after;\n");

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_GE(Count(tree, GrammarKind::LambdaExpression), 1);
    EXPECT_EQ(Count(tree, GrammarKind::FunctionDefinition), 1);
    // The member declaration `void AddComponent();` plus `int after;`.
    EXPECT_EQ(Count(tree, GrammarKind::Declaration), 2);
}

TEST(ParseTreeSpec, LoneEllipsisInParenthesesStillReportsAnError)
{
    const auto tree = heimdall::ParseTree::Parse("int f() { int x = (...); return x; }\n");

    EXPECT_FALSE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, ParsesFunctionDeclarationsAndClassMemberPrototypes)
{
    const auto tree = heimdall::ParseTree::Parse(
        "int transform(const Widget& input, int scale = 1);\n"
        "struct Widget {\n"
        "  Widget();\n"
        "  int value() const;\n"
        "  int data;\n"
        "};\n");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ParameterDeclaration), 2);
    // Includes the constructor's name, which must remain a declarator rather
    // than being consumed as a return-type specifier.
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclaredName), 6);
}

TEST(ParseTreeSpec, ParsesModuleUnitsConceptsAndRequiresClauses)
{
    const auto tree = heimdall::ParseTree::Parse(
        "export module sample.core;\n"
        "import std;\n"
        "export import :detail;\n"
        "template<class T> concept HasValue = requires(T value) { value.get(); };\n"
        "template<class T> void use(T value) requires HasValue<T> { }\n");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ModuleDeclaration), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ImportDeclaration), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ConceptDefinition), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RequiresExpression), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Requirement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RequiresClause), 1);
}

TEST(ParseTreeSpec, ParsesComplexDeclaratorsWithPointersArraysAndQualifiers)
{
    const auto tree = heimdall::ParseTree::Parse(
        "int (*fp)(int, char);\n"
        "int values[3][4];\n"
        "const char* const* argv;\n"
        "int* const p = nullptr;\n"
        "int& ref = values[0][0];\n"
        "std::vector<int>::iterator it;\n"
        "int Widget::*mp;\n");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_GE(Count(tree, heimdall::GrammarKind::DeclaredName), 7);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::PointerOperator), 4);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::ArraySuffix), 2);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::FunctionSuffix), 1);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::NestedNameSpecifier), 1);
}

TEST(ParseTreeSpec, ParsesFunctionSuffixesWithTrailingReturnNoexceptAndAttributes)
{
    const auto tree = heimdall::ParseTree::Parse(
        "[[nodiscard]] auto compute(int x) -> int;\n"
        "void stable() noexcept;\n"
        "void guarded() noexcept(true);\n"
        "struct Flags { int x : 3; unsigned y : 4; };\n");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TrailingReturnType), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::NoexceptSpecifier), 2);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::AttributeSpecifier), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::BitfieldSuffix), 2);
}

TEST(ParseTreeSpec, ParsesLeadingRequiresClausesBeforeDeclarationsAndDefinitions)
{
    const auto tree = heimdall::ParseTree::Parse(
        "template<class T> requires HasValue<T> void use(T value);\n"
        "template<class T> requires Sortable<T> void sort(T& value) { }\n"
        "template<class T> void check(T value) requires Checkable<T> && Printable<T>;\n");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::TemplateDeclaration), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RequiresClause), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1);
}

TEST(ParseTreeSpec, ParsesEnumDefinitionsWithCommaSeparatedEnumerators)
{
    const auto tree = heimdall::ParseTree::Parse(
        "namespace fs = std::filesystem;\n"
        "namespace\n"
        "{\n"
        "enum class Command\n"
        "{\n"
        "    Lint,\n"
        "    Check,\n"
        "    Format = 4,\n"
        "    Parse = Lint | Check\n"
        "};\n"
        "}\n"
        "enum Old { A = 1 << 2, B, C };\n"
        "enum class Mode : unsigned char { Off, On };\n");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RecordDefinition), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Enumerator), 9);
    // 9 enumerators plus the `fs` namespace-alias name.
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclaredName), 10);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::NamespaceDefinition), 1);
}

TEST(ParseTreeSpec, ReportsMissingSemicolonBetweenStructMembers)
{
    constexpr std::string_view source =
        "struct Options\n"
        "{\n"
        "    int standard = 1\n"
        "    int compile_commands\n"
        "    int inputs;\n"
        "};\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(tree.Diagnostics().size(), 2);
    EXPECT_EQ(tree.Diagnostics()[0].message, "expected ';' before 'int'");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("int compile_commands"));
    EXPECT_EQ(tree.Diagnostics()[1].message, "expected ';' before 'int'");
    EXPECT_EQ(tree.Diagnostics()[1].offset, source.find("int inputs"));
    // Shrunk declaration nodes must still be contained in their parents.
    const auto nodes = TestNodes(tree);
    for (std::size_t i = 1; i < nodes.size(); ++i)
    {
        const auto& node = nodes[i];
        const auto& parent = nodes[node.parent];
        EXPECT_LE(parent.first_token, node.first_token);
        EXPECT_LE(node.first_token + node.token_count, parent.first_token + parent.token_count);
    }
}

TEST(ParseTreeSpec, ReportsMissingSemicolonBetweenLocalDeclarations)
{
    constexpr std::string_view source =
        "int f()\n"
        "{\n"
        "    int first = 1\n"
        "    int second = first;\n"
        "    return second;\n"
        "}\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(tree.Diagnostics().size(), 1);
    EXPECT_EQ(tree.Diagnostics()[0].message, "expected ';' before 'int'");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("int second"));
}

TEST(ParseTreeSpec, ReportsMissingSemicolonBetweenExpressionStatements)
{
    constexpr std::string_view source =
        "void g()\n"
        "{\n"
        "    run()\n"
        "    stop();\n"
        "}\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(tree.Diagnostics().size(), 1);
    EXPECT_EQ(tree.Diagnostics()[0].message, "expected ';' before 'stop'");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("stop"));
}

TEST(ParseTreeSpec, ReportsMissingSemicolonBeforeReturn)
{
    constexpr std::string_view source =
        "int f()\n"
        "{\n"
        "    x = 1\n"
        "    return 2;\n"
        "}\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(tree.Diagnostics().size(), 1);
    EXPECT_EQ(tree.Diagnostics()[0].message, "expected ';' before return statement");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("return 2"));
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ReturnStatement), 1);
}

TEST(ParseTreeSpec, ReportsGccStyleMissingPrimaryExpression)
{
    constexpr std::string_view source = "int f() { return 1 + ; }";
    const auto tree = heimdall::ParseTree::Parse(source);
    const auto diagnostic = std::ranges::find_if(tree.Diagnostics(),[](const auto& item)
        {
            return item.message == "expected primary-expression before ';' token";
        });

    ASSERT_NE(diagnostic, tree.Diagnostics().end());
    EXPECT_EQ(diagnostic->offset, source.find(';'));
}

TEST(ParseTreeSpec, ReportsBreakAndContinueOutsideValidControlContexts)
{
    const std::string source = "int f() { break; continue; }";
    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    EXPECT_EQ(tree.Diagnostics()[0].message, "break statement not within loop or switch");
    EXPECT_EQ(tree.Diagnostics()[1].message, "continue statement not within a loop");
}

TEST(ParseTreeSpec, AllowsBreakAndContinueInsideTheirControlContexts)
{
    const std::string source =
        "int f() { while (true) { break; continue; } "
        "switch (0) { case 0: break; } }";
    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, LoopContextDoesNotEscapeIntoLambda)
{
    const std::string source =
        "int f() { while (true) { auto callback = [] { break; }; } }";
    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].message, "break statement not within loop or switch");
}

TEST(ParseTreeSpec, ReportsCaseAndDefaultLabelsOutsideSwitch)
{
    const std::string source = "int f() { case 1: return 1; default: return 0; }";
    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    EXPECT_EQ(tree.Diagnostics()[0].message, "case label not within a switch statement");
    EXPECT_EQ(tree.Diagnostics()[1].message, "case label not within a switch statement");
}

TEST(ParseTreeSpec, ReportsMultipleDefaultLabelsWithinOneSwitch)
{
    const std::string source =
        "int f(int value) { switch (value) { default: break; default: break; } }";
    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].message, "multiple default labels in one switch");
}

TEST(ParseTreeSpec, NestedSwitchesKeepIndependentDefaultLabels)
{
    const std::string source =
        "int f(int value) { switch (value) { default: switch (value) { default: break; } } }";
    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, ReportsDuplicateIntegerCaseValues)
{
    const std::string source =
        "int f(int value) { switch (value) { case 1: break; case 0x1ULL: break; "
        "case 01: break; case -0: break; case 0b0: break; case 0: break; } }";
    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 4U);
    for (const auto& diagnostic : tree.Diagnostics())
    {
        EXPECT_EQ(diagnostic.message, "duplicate case value");
    }
}

TEST(ParseTreeSpec, NestedSwitchesKeepIndependentCaseValues)
{
    const std::string source =
        "int f(int value) { switch (value) { case 1: "
        "switch (value) { case 1: break; } break; } }";
    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, ReportsSwitchWithoutDefaultWhenGccWarningIsEnabled)
{
    const std::string source = "int f(int value) { switch (value) { case 1: break; } }";
    const std::vector<std::string> warningOptions = {"-Wswitch-default"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "switch missing default case [-Wswitch-default]");
    EXPECT_EQ(tree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
    EXPECT_EQ(tree.Diagnostics()[0].code, "syntax/switch-default");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("value", source.find("switch")));
}

TEST(ParseTreeSpec, SwitchDefaultWarningIsNotEnabledByWall)
{
    const std::string source = "int f(int value) { switch (value) { case 1: break; } }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, SwitchDefaultWarningIsSuppressedByDefaultLabel)
{
    const std::string source = "int f(int value) { switch (value) { default: break; } }";
    const std::vector<std::string> warningOptions = {"-Wswitch-default"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, GccErrorSwitchDefaultEnablesAndPromotesWarning)
{
    const std::string source = "int f(int value) { switch (value) { case 1: break; } }";
    const std::vector<std::string> warningOptions = {"-Werror=switch-default"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "switch missing default case [-Werror=switch-default]");
    EXPECT_EQ(tree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccSwitchWarningListsUncoveredEnumValues)
{
    const std::string source =
        "enum Choice { First, Second, Third };\n"
        "void f(Choice choice) { switch (choice) { case First: break; } }\n";
    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wall"};
    options.ApplyGccWarningOptions(warningOptions);
    ASSERT_TRUE(options.warnSwitch);

    const auto tree = heimdall::ParseTree::Parse(source, options);

    std::size_t enumCount = 0;
    std::size_t switchCount = 0;
    for (std::size_t node = 0; node < tree.NodesSoA().size(); ++node)
    {
        enumCount += tree.NodesSoA().Kind(node) == heimdall::GrammarKind::RecordDefinition ? 1U : 0U;
        switchCount += tree.NodesSoA().Kind(node) == heimdall::GrammarKind::SwitchStatement ? 1U : 0U;
    }

    EXPECT_EQ(enumCount, 1U);
    EXPECT_EQ(switchCount, 1U);
    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "enumeration value 'Second' not handled in switch [-Wswitch]");
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "enumeration value 'Third' not handled in switch [-Wswitch]");
}

TEST(ParseTreeSpec, GccSwitchEnumWarningIncludesEnumsWithDefaultLabels)
{
    const std::string source =
        "enum class Choice { First, Second };\n"
        "void f(Choice choice) { switch (choice) { default: break; } }\n";
    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wswitch-enum"};
    options.ApplyGccWarningOptions(warningOptions);

    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "enumeration value 'First' not handled in switch [-Wswitch-enum]");
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "enumeration value 'Second' not handled in switch [-Wswitch-enum]");

    heimdall::ParserOptions errorOptions;
    const std::vector<std::string> errorArguments = {"-Werror=switch-enum"};
    errorOptions.ApplyGccWarningOptions(errorArguments);
    const auto errorTree = heimdall::ParseTree::Parse(source, errorOptions);

    ASSERT_EQ(errorTree.Diagnostics().size(), 2U);
    EXPECT_EQ(errorTree.Diagnostics()[0].message,
              "enumeration value 'First' not handled in switch [-Werror=switch-enum]");
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccSwitchWarningDoesNotReportMissingEnumCasesWithDefault)
{
    const std::string source =
        "enum Choice { First, Second };\n"
        "void f(Choice choice) { switch (choice) { default: break; } }\n";
    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wall"};
    options.ApplyGccWarningOptions(warningOptions);

    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, GccSwitchUnreachableWarnsOnStatementsBeforeFirstCase)
{
    const std::string source = "void f(int value) { switch (value) { value = 3; case 1: break; } }\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "statement will never be executed [-Wswitch-unreachable]");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("value = 3"));
    EXPECT_EQ(tree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
}

TEST(ParseTreeSpec, GccSwitchUnreachableAllowsDeclarationsBeforeFirstCase)
{
    const std::string source = "void f(int value) { switch (value) { int local; case 1: break; } }\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, GccSwitchUnreachableWarnsForNestedBlocksButNotEmptyOrCompileTimeStatements)
{
    const std::string source =
        "void f(int value) { switch (value) { { value++; } case 1: break; } }\n"
        "void g(int value) { switch (value) { ; static_assert(true); case 1: break; } }\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "statement will never be executed [-Wswitch-unreachable]");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("{ value++; }"));
}

TEST(ParseTreeSpec, GccSwitchUnreachableHonorsDisableAndErrorOptions)
{
    const std::string source = "void f(int value) { switch (value) { value = 3; case 1: break; } }\n";
    heimdall::ParserOptions disabledOptions;
    const std::vector<std::string> disabledArguments = {"-Wno-switch-unreachable"};
    disabledOptions.ApplyGccWarningOptions(disabledArguments);

    const auto disabledTree = heimdall::ParseTree::Parse(source, disabledOptions);

    EXPECT_TRUE(disabledTree.Diagnostics().empty());

    heimdall::ParserOptions errorOptions;
    const std::vector<std::string> errorArguments = {"-Werror=switch-unreachable"};
    errorOptions.ApplyGccWarningOptions(errorArguments);

    const auto errorTree = heimdall::ParseTree::Parse(source, errorOptions);

    ASSERT_EQ(errorTree.Diagnostics().size(), 1U);
    EXPECT_EQ(errorTree.Diagnostics()[0].message,
              "statement will never be executed [-Werror=switch-unreachable]");
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, ExtraWarnsWhenASwitchCaseFallsThrough)
{
    const std::string source =
        "int f(int value) {\n"
        "  switch (value) {\n"
        "    case 0: value++;\n"
        "    case 1: return value;\n"
        "    case 2: break;\n"
        "    default: return 0;\n"
        "  }\n"
        "}\n";
    const std::vector<std::string> warningOptions = {"-Wextra"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);

    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].code, "syntax/implicit-fallthrough");
    EXPECT_EQ(tree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "this statement may fall through [-Wimplicit-fallthrough=]");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("value++"));
}

TEST(ParseTreeSpec, FallthroughCommentsAndTerminatingStatementsSuppressWarning)
{
    const std::string source =
        "int f(int value) {\n"
        "  switch (value) {\n"
        "    case 0: value++; // fall through\n"
        "    case 1: return value;\n"
        "    case 2: value++; [[fallthrough]];\n"
        "    case 3: break;\n"
        "    case 4: if (value) return value; else throw value;\n"
        "    default: return 0;\n"
        "  }\n"
        "}\n";
    const std::string sourceWithImplicitFallthrough =
        "int f(int value) {\n"
        "  switch (value) {\n"
        "    case 0: value++;\n"
        "    case 1: return value;\n"
        "    default: return 0;\n"
        "  }\n"
        "}\n";
    const std::vector<std::string> warningOptions = {"-Wextra"};
    const std::vector<std::string> disabledOptions = {"-Wextra", "-Wno-implicit-fallthrough"};
    const std::vector<std::string> errorOptions = {"-Werror=implicit-fallthrough"};
    const auto makeOptions = [](const std::vector<std::string>& arguments)
    {
        heimdall::ParserOptions options;
        options.ApplyGccWarningOptions(arguments);
        return options;
    };

    const auto commentedTree = heimdall::ParseTree::Parse(source, makeOptions(warningOptions));
    const auto disabledTree = heimdall::ParseTree::Parse(source, makeOptions(disabledOptions));
    const auto errorTree = heimdall::ParseTree::Parse(
        sourceWithImplicitFallthrough, makeOptions(errorOptions));

    EXPECT_TRUE(commentedTree.Diagnostics().empty());
    EXPECT_TRUE(disabledTree.Diagnostics().empty());
    ASSERT_EQ(errorTree.Diagnostics().size(), 1U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(errorTree.Diagnostics()[0].message,
              "this statement may fall through [-Werror=implicit-fallthrough]");
}

TEST(ParseTreeSpec, NonFallthroughCommentDoesNotSuppressWarning)
{
    const std::string source =
        "int f(int value) {\n"
        "  switch (value) {\n"
        "    case 0: value++; // do not fall through\n"
        "    case 1: return value;\n"
        "    default: return 0;\n"
        "  }\n"
        "}\n";
    const std::vector<std::string> warningOptions = {"-Wextra"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);

    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].code, "syntax/implicit-fallthrough");
}

TEST(ParseTreeSpec, ExtraWarnsAboutEmptyIfElseAndDoBodies)
{
    const std::string source =
        "void f(bool value) { if (value); while (value); for (; value;); "
        "if (value) {} else; do; while (value); }";
    const std::vector<std::string> warningOptions = {"-Wextra"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 3U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "suggest braces around empty body in an 'if' statement [-Wempty-body]");
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "suggest braces around empty body in an 'else' statement [-Wempty-body]");
    EXPECT_EQ(tree.Diagnostics()[2].message,
              "suggest explicit braces around empty body in 'do' statement [-Wempty-body]");
    for (const auto& diagnostic : tree.Diagnostics())
    {
        EXPECT_EQ(diagnostic.severity, heimdall::GrammarDiagnosticSeverity::Warning);
        EXPECT_EQ(diagnostic.code, "syntax/empty-body");
    }
}

TEST(ParseTreeSpec, EmptyBodyWarningIsNotEnabledByWall)
{
    const std::string source = "void f(bool value) { if (value); }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, EmptyBodyWarningCanBeDisabledSpecifically)
{
    const std::string source = "void f(bool value) { if (value); }";
    const std::vector<std::string> warningOptions = {"-Wextra", "-Wno-empty-body"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, GccErrorEmptyBodyEnablesAndPromotesWarning)
{
    const std::string source = "void f(bool value) { if (value); }";
    const std::vector<std::string> warningOptions = {"-Werror=empty-body"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "suggest braces around empty body in an 'if' statement [-Werror=empty-body]");
    EXPECT_EQ(tree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, WallReportsMisleadingIndentationAfterUnbracedIf)
{
    const std::string source =
        "void first(); void second();\n"
        "void f(bool flag) {\n"
        "  if (flag)\n"
        "    first();\n"
        "    second();\n"
        "  while (flag)\n"
        "    first();\n"
        "    second();\n"
        "  for (; flag; )\n"
        "    first();\n"
        "    second();\n"
        "}\n";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);

    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 3U);
    const std::vector<std::string> clauses = {"if", "while", "for"};
    for (std::size_t index = 0; index < clauses.size(); ++index)
    {
        const auto& diagnostic = tree.Diagnostics()[index];
        EXPECT_EQ(diagnostic.code, "syntax/misleading-indentation");
        EXPECT_EQ(diagnostic.severity, heimdall::GrammarDiagnosticSeverity::Warning);
        EXPECT_EQ(diagnostic.message,
                  "this '" + clauses[index] + "' clause does not guard... [-Wmisleading-indentation]");
        EXPECT_EQ(diagnostic.offset, source.find(clauses[index]));
    }
}

TEST(ParseTreeSpec, MisleadingIndentationWarningCanBeDisabledAndPromoted)
{
    const std::string source =
        "void first(); void second();\n"
        "void f(bool flag) {\n"
        "  if (flag)\n"
        "    first();\n"
        "    second();\n"
        "}\n";
    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-misleading-indentation"};
    const std::vector<std::string> errorOptions = {"-Werror=misleading-indentation"};
    heimdall::ParserOptions disabled;
    disabled.ApplyGccWarningOptions(disabledOptions);
    const heimdall::ParserOptions promoted = [&]
    {
        heimdall::ParserOptions result;
        result.ApplyGccWarningOptions(errorOptions);
        return result;
    }
    ();

    const auto cleanTree = heimdall::ParseTree::Parse(source, disabled);
    const auto errorTree = heimdall::ParseTree::Parse(source, promoted);

    EXPECT_TRUE(cleanTree.Diagnostics().empty());
    ASSERT_EQ(errorTree.Diagnostics().size(), 1U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(errorTree.Diagnostics()[0].message,
              "this 'if' clause does not guard... [-Werror=misleading-indentation]");
}

TEST(ParseTreeSpec, ReportsEmptyControlConditions)
{
    constexpr std::string_view source = "int f() { if () return 1; while () return 2; }";
    const auto tree = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(tree.Diagnostics().size(), 2u);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "expected primary-expression before ')' token");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("if ()") + 4);
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "expected primary-expression before ')' token");
    EXPECT_EQ(tree.Diagnostics()[1].offset, source.find("while ()") + 7);
}

TEST(ParseTreeSpec, ReportsEmptyConditionAfterIfInitStatement)
{
    constexpr std::string_view source =
        "void f() { for (;;) {} if (int value = 1; ) {} if (int other = 2) {} }";
    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 1u);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "expected primary-expression before ')' token");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("; )") + 2);
}

TEST(ParseTreeSpec, ReportsMissingExpressionAtEndOfInput)
{
    constexpr std::string_view source = "int f() { return 1 +";
    const auto tree = heimdall::ParseTree::Parse(source);
    const auto diagnostic = std::ranges::find_if(tree.Diagnostics(),[](const auto& item)
        {
            return item.message == "expected primary-expression at end of input";
        });

    ASSERT_NE(diagnostic, tree.Diagnostics().end());
    EXPECT_EQ(diagnostic->offset, source.size());
}

TEST(ParseTreeSpec, ReportsDanglingElseOnlyWhenGccWarningIsEnabled)
{
    constexpr std::string_view source =
        "void f(bool first, bool second) { if (first) if (second) f(first, second); "
        "else f(second, first); }";
    const auto quiet = heimdall::ParseTree::Parse(source);
    EXPECT_TRUE(quiet.Diagnostics().empty());

    heimdall::ParserOptions options;
    const std::vector<std::string> warning_flags
    {
        "-Wall"
    };
    options.ApplyGccWarningOptions(warning_flags);
    const auto warned = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warned.Diagnostics().size(), 1u);
    EXPECT_EQ(warned.Diagnostics()[0].severity,
              heimdall::GrammarDiagnosticSeverity::Warning);
    EXPECT_EQ(warned.Diagnostics()[0].code, "syntax/dangling-else");
    EXPECT_EQ(warned.Diagnostics()[0].offset, source.find("if (first)") + 3);
    EXPECT_EQ(warned.Diagnostics()[0].message,
              "suggest explicit braces to avoid ambiguous 'else' [-Wdangling-else]");

    const std::vector<std::string> disabled_flags
    {
        "-Wall", "-Wno-dangling-else"
    };
    options.ApplyGccWarningOptions(disabled_flags);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> error_flags
    {
        "-Werror=dangling-else"
    };
    options.ApplyGccWarningOptions(error_flags);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1u);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error.Diagnostics()[0].message,
              "suggest explicit braces to avoid ambiguous 'else' [-Werror=dangling-else]");

    const std::vector<std::string> warning_override_flags
    {
        "-Wall", "-Werror", "-Wno-error=dangling-else"
    };
    options.ApplyGccWarningOptions(warning_override_flags);
    const auto warning_override = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(warning_override.Diagnostics().size(), 1u);
    EXPECT_EQ(warning_override.Diagnostics()[0].severity,
              heimdall::GrammarDiagnosticSeverity::Warning);

    const std::vector<std::string> specific_error_flags
    {
        "-Werror=dangling-else", "-Wno-error=parentheses"
    };
    options.ApplyGccWarningOptions(specific_error_flags);
    const auto specific_error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(specific_error.Diagnostics().size(), 1u);
    EXPECT_EQ(specific_error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, ReportsGccParenthesesWarningsInConditions)
{
    const auto source =
        "int f(int x, int y, int z) { if (x = y) return 1; "
        "if (x < y < z) return 2; if (x && y || z) return 3; }";
    heimdall::ParserOptions options;
    options.warnParentheses = true;
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 3U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "suggest parentheses around assignment used as truth value [-Wparentheses]");
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "comparisons like 'X<=Y<=Z' do not have their mathematical meaning [-Wparentheses]");
    EXPECT_EQ(tree.Diagnostics()[2].message,
              "suggest parentheses around '&&' within '||' [-Wparentheses]");
    for (const auto& diagnostic : tree.Diagnostics())
    {
        EXPECT_EQ(diagnostic.severity, heimdall::GrammarDiagnosticSeverity::Warning);
        EXPECT_EQ(diagnostic.code, "syntax/parentheses");
    }
}

TEST(ParseTreeSpec, PromotesGccParenthesesWarningsToErrors)
{
    const std::string source = "int f(int x, int y) { if (x = y) return 1; }";
    const std::vector<std::string> warningOptions = {"-Werror=parentheses"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "suggest parentheses around assignment used as truth value [-Werror=parentheses]");
}

TEST(ParseTreeSpec, DoesNotTreatSeparateComparisonsAsChained)
{
    const auto tree = heimdall::ParseTree::Parse(
        "int f(int x, int y, int z) { if (x < y && y < z) return 1; }",
        []
        {
            heimdall::ParserOptions options;
            options.warnParentheses = true;
            return options;
        }
        ());

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, ReportsLogicalNotAppliedToComparison)
{
    const std::string source =
        "int f(int value, int limit) { if (!value > limit) return 1; }";
    heimdall::ParserOptions options;
    options.warnLogicalNotParentheses = true;
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "logical not is only applied to the left hand side of comparison "
        "[-Wlogical-not-parentheses]");
    EXPECT_EQ(tree.Diagnostics()[0].code, "syntax/logical-not-parentheses");
}

TEST(ParseTreeSpec, ParenthesizedLogicalNotComparisonDoesNotWarn)
{
    const std::string source =
        "int f(int value, int limit) { if ((!value) > limit) return 1; }";
    heimdall::ParserOptions options;
    options.warnLogicalNotParentheses = true;
    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, WallEnablesLogicalNotParenthesesWarning)
{
    const std::string source =
        "int f(int value, int limit) { if (!value > limit) return 1; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
    EXPECT_EQ(tree.Diagnostics()[0].code, "syntax/logical-not-parentheses");
}

TEST(ParseTreeSpec, WallWarnsWhenVariableInitializesItself)
{
    const std::string source = "int f() { int value = value; return value; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/uninitialized");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "'value' is used uninitialized [-Wuninitialized]");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-init-self"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Wall", "-Werror=uninitialized"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);

}

TEST(ParseTreeSpec, WallWarnsWhenPointerIsComparedWithStringLiteral)
{
    const std::string source =
        "bool equal(const char* value) { return value == \"text\"; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/address");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "comparison with string literal results in unspecified behavior [-Waddress]");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-address"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Wall", "-Werror=address"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);

}

TEST(ParseTreeSpec, WallWarnsWhenLocalVariableIsUnused)
{
    const std::string source = "int f() { int unused; return 0; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/unused-variable");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "unused variable 'unused' [-Wunused-variable]");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-unused-variable"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Wall", "-Werror=unused-variable"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, WallWarnsWhenCharIsUsedAsAnArraySubscript)
{
    const std::string source = "void f(const char index, int* values) { values[index] = 1; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/char-subscripts");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "array subscript has type 'char' [-Wchar-subscripts]");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-char-subscripts"};
    heimdall::ParserOptions disabled;
    disabled.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, disabled).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Wall", "-Werror=char-subscripts"};
    heimdall::ParserOptions errorOptionsParsed;
    errorOptionsParsed.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, errorOptionsParsed);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);

    const std::string otherCharacterTypes =
        "void g(signed char index, int* values) { values[index] = 1; } "
        "void h(unsigned char index, int* values) { values[index] = 1; }";
    EXPECT_TRUE(heimdall::ParseTree::Parse(otherCharacterTypes, options).Diagnostics().empty());
}

TEST(ParseTreeSpec, WallWarnsWhenAnExpressionStatementHasNoEffect)
{
    const std::string source =
        "void f(int value) { 1 + 2; value; value + 1; true; (value); sizeof(value); "
        "static_cast<int>(value); (void)value; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 7U);
    for (const auto& diagnostic : warning.Diagnostics())
    {
        EXPECT_EQ(diagnostic.code, "syntax/unused-value");
        EXPECT_EQ(diagnostic.message, "statement has no effect [-Wunused-value]");
    }

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-unused-value"};
    heimdall::ParserOptions disabled;
    disabled.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, disabled).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Wall", "-Werror=unused-value"};
    heimdall::ParserOptions errorOptionsParsed;
    errorOptionsParsed.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, errorOptionsParsed);
    ASSERT_EQ(error.Diagnostics().size(), 7U);
    for (const auto& diagnostic : error.Diagnostics())
    {
        EXPECT_EQ(diagnostic.severity, heimdall::GrammarDiagnosticSeverity::Error);
    }
}

TEST(ParseTreeSpec, GccSignCompareWarnsForSignedAndUnsignedOperands)
{
    const std::string source =
        "void f(int signedValue, unsigned unsignedValue) { "
        "if (signedValue < unsignedValue) {} if (unsignedValue == signedValue) {} }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 2U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/sign-compare");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "comparison of integer expressions of different signedness: 'int' and "
        "'unsigned int' [-Wsign-compare]");
    EXPECT_EQ(warning.Diagnostics()[1].message,
              "comparison of integer expressions of different signedness: 'unsigned int' and "
        "'int' [-Wsign-compare]");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-sign-compare"};
    heimdall::ParserOptions disabled;
    disabled.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, disabled).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=sign-compare"};
    heimdall::ParserOptions errorOptionsParsed;
    errorOptionsParsed.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, errorOptionsParsed);
    ASSERT_EQ(error.Diagnostics().size(), 2U);
    for (const auto& diagnostic : error.Diagnostics())
    {
        EXPECT_EQ(diagnostic.severity, heimdall::GrammarDiagnosticSeverity::Error);
    }
}

TEST(ParseTreeSpec, WallWarnsAboutIntegerArithmeticInBooleanContexts)
{
    const std::string source =
        "int f(int left, int right, unsigned value) { "
        "if (left * right) {} if (left + right) {} if (left & right) {} "
        "if (left << right) {} if (value << right) {} if (left ? 2 : 3) {} "
        "if (left ? 1 : 0) {} for (left = 0; 1 << left; ++left) {} return 0; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 4U);
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "'*' in boolean context, suggest '&&' instead [-Wint-in-bool-context]");
    EXPECT_EQ(warning.Diagnostics()[1].message,
              "'<<' in boolean context, did you mean '<'? [-Wint-in-bool-context]");
    EXPECT_EQ(warning.Diagnostics()[2].message,
              "'?:' using integer constants in boolean context, the expression will always "
        "evaluate to 'true' [-Wint-in-bool-context]");
    EXPECT_EQ(warning.Diagnostics()[3].message,
              "'<<' in boolean context, did you mean '<'? [-Wint-in-bool-context]");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-int-in-bool-context"};
    heimdall::ParserOptions disabled;
    disabled.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, disabled).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=int-in-bool-context"};
    heimdall::ParserOptions errorOptionsParsed;
    errorOptionsParsed.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, errorOptionsParsed);
    ASSERT_EQ(error.Diagnostics().size(), 4U);
    for (const auto& diagnostic : error.Diagnostics())
    {
        EXPECT_EQ(diagnostic.severity, heimdall::GrammarDiagnosticSeverity::Error);
    }
}

TEST(ParseTreeSpec, WallWarnsWhenLocalVariableIsSetButNeverRead)
{
    const std::string source = "void f() { int value = 0; value = 1; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/unused-but-set-variable");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "variable 'value' set but not used [-Wunused-but-set-variable=]");

    const std::vector<std::string> disabledOptions = {
        "-Wall", "-Wno-unused-but-set-variable"};
    heimdall::ParserOptions disabled;
    disabled.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, disabled).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {
        "-Wall", "-Werror=unused-but-set-variable"};
    heimdall::ParserOptions errorOptionsParsed;
    errorOptionsParsed.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, errorOptionsParsed);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, UnusedButSetVariableLevelsMatchGcc)
{
    const std::string incrementSource = "void f() { int value = 0; ++value; }";
    const std::vector<std::string> levelOneOptions = {"-Wunused-but-set-variable=1"};
    heimdall::ParserOptions levelOne;
    levelOne.ApplyGccWarningOptions(levelOneOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(incrementSource, levelOne).Diagnostics().empty());

    const std::vector<std::string> levelTwoOptions = {"-Wunused-but-set-variable=2"};
    heimdall::ParserOptions levelTwo;
    levelTwo.ApplyGccWarningOptions(levelTwoOptions);
    const auto incrementWarning = heimdall::ParseTree::Parse(incrementSource, levelTwo);
    ASSERT_EQ(incrementWarning.Diagnostics().size(), 1U);
    EXPECT_EQ(incrementWarning.Diagnostics()[0].code, "syntax/unused-but-set-variable");

    const std::string compoundSource = "void f() { int value = 0; value += 2; }";
    const auto levelTwoCompound = heimdall::ParseTree::Parse(compoundSource, levelTwo);
    EXPECT_TRUE(levelTwoCompound.Diagnostics().empty());

    const std::vector<std::string> levelThreeOptions = {"-Wunused-but-set-variable=3"};
    heimdall::ParserOptions levelThree;
    levelThree.ApplyGccWarningOptions(levelThreeOptions);
    const auto compoundWarning = heimdall::ParseTree::Parse(compoundSource, levelThree);
    ASSERT_EQ(compoundWarning.Diagnostics().size(), 1U);
    EXPECT_EQ(compoundWarning.Diagnostics()[0].code, "syntax/unused-but-set-variable");
}

TEST(ParseTreeSpec, WallWarnsWhenLabelIsUnused)
{
    const std::string source = "void f() { unused: ; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/unused-label");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "label 'unused' defined but not used [-Wunused-label]");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-unused-label"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Wall", "-Werror=unused-label"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);

    const std::string referencedSource = "void f() { goto target; target: ; }";
    const auto referenced = heimdall::ParseTree::Parse(referencedSource, options);
    EXPECT_TRUE(referenced.Diagnostics().empty());
}

TEST(ParseTreeSpec, WallWarnsWhenStaticFunctionIsUnused)
{
    const std::string source = "static void unused() {} int main() { return 0; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/unused-function");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "'void unused()' defined but not used [-Wunused-function]");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-unused-function"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Wall", "-Werror=unused-function"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, WallWarnsWhenLocalTypedefIsUnused)
{
    const std::string source = "void f() { using Alias = int; }";
    const std::vector<std::string> warningOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/unused-local-typedefs");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "typedef 'using Alias = int' locally defined but not used "
        "[-Wunused-local-typedefs]");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-unused-local-typedefs"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Wall", "-Werror=unused-local-typedefs"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);

    const std::string referencedSource = "void f() { using Alias = int; Alias value; }";
    const auto referenced = heimdall::ParseTree::Parse(referencedSource, options);
    EXPECT_TRUE(referenced.Diagnostics().empty());
}

TEST(ParseTreeSpec, ExtraWarnsWhenFunctionParameterIsUnused)
{
    const std::string source = "void f(int unused, int used) { (void)used; }";
    const std::vector<std::string> warningOptions = {"-Wall", "-Wextra"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/unused-parameter");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "unused parameter 'unused' [-Wunused-parameter]");

    const std::vector<std::string> disabledOptions = {
        "-Wall", "-Wextra", "-Wno-unused-parameter"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {
        "-Wall", "-Wextra", "-Werror=unused-parameter"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, WarnsAboutComparisonPrecedenceWithBitwiseOperators)
{
    const auto source =
        "int f(int a, int b, int c) { if (a & b == c) return 1; "
        "if (a == b & c) return 2; }";
    heimdall::ParserOptions options;
    options.warnParentheses = true;
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "suggest parentheses around comparison in operand of '&' [-Wparentheses]");
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "suggest parentheses around comparison in operand of '&' [-Wparentheses]");
}

TEST(ParseTreeSpec, ExplicitParenthesesSilenceComparisonPrecedenceWarning)
{
    const std::string source =
        "int f(int a, int b, int c) { if (a & (b == c)) return 1; "
        "if (a > b ? c & b : c) return 2; }";
    heimdall::ParserOptions options;
    options.warnParentheses = true;
    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, ReportsEqualLogicalOperandsWhenGccOptionIsEnabled)
{
    const auto source =
        "int f(int a, int b) { if (a && a) return 1; if (a || a) return 2; "
        "if ((a < b) && (a < b)) return 3; }";
    heimdall::ParserOptions options;
    options.warnLogicalOp = true;
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 3U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "logical 'and' of equal expressions [-Wlogical-op]");
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "logical 'or' of equal expressions [-Wlogical-op]");
    EXPECT_EQ(tree.Diagnostics()[2].message,
              "logical 'and' of equal expressions [-Wlogical-op]");
}

TEST(ParseTreeSpec, LogicalOpWarningRequiresItsGccOption)
{
    const std::string source = "int f(int a) { if (a && a) return 1; }";
    const std::vector<std::string> wallOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(wallOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, GccUndefWarnsOnlyForUndefinedIdentifiersEvaluatedInIf)
{
    const std::string source =
        "#define DEFINED_ZERO 0\n"
        "#if UNDEFINED_FLAG\n"
        "int selected;\n"
        "#endif\n"
        "#if DEFINED_ZERO\n"
        "int skipped;\n"
        "#endif\n"
        "#if 0 && SHORT_CIRCUITED\n"
        "#endif\n"
        "#if 1 || ALSO_SHORT_CIRCUITED\n"
        "#endif\n";
    heimdall::ParserOptions options;
    const auto unconfigured = heimdall::ParseTree::Parse(source, options);
    EXPECT_TRUE(unconfigured.Diagnostics().empty());

    const std::vector<std::string> warningOptions = {"-Wundef"};
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
    EXPECT_EQ(warning.Diagnostics()[0].code, "preprocessor/undefined-in-if");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "'UNDEFINED_FLAG' is not defined, evaluates to '0' [-Wundef]");
    EXPECT_EQ(warning.Source().substr(warning.Diagnostics()[0].offset, 14), "UNDEFINED_FLAG");

    const std::vector<std::string> disabledOptions = {"-Wundef", "-Wno-undef"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=undef"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error.Diagnostics()[0].message,
              "'UNDEFINED_FLAG' is not defined, evaluates to '0' [-Werror=undef]");
}

TEST(ParseTreeSpec, GccUndefWarnsAtMacroReplacementForExpandedIdentifiers)
{
    const std::string source =
        "#define IS_MISSING MISSING_MACRO\n"
        "#if IS_MISSING\n"
        "#endif\n"
        "#define USE_TWO (MISSING_A + MISSING_B)\n"
        "#if USE_TWO\n"
        "#endif\n"
        "#define ZEROISH 0\n"
        "#if ZEROISH\n"
        "#endif\n";
    const std::vector<std::string> warningOptions = {"-Wundef"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 3U);
    EXPECT_EQ(tree.Source().substr(tree.Diagnostics()[0].offset, 13), "MISSING_MACRO");
    EXPECT_EQ(tree.Source().substr(tree.Diagnostics()[1].offset, 9), "MISSING_A");
    EXPECT_EQ(tree.Source().substr(tree.Diagnostics()[2].offset, 9), "MISSING_B");
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "'MISSING_MACRO' is not defined, evaluates to '0' [-Wundef]");
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "'MISSING_A' is not defined, evaluates to '0' [-Wundef]");
    EXPECT_EQ(tree.Diagnostics()[2].message,
              "'MISSING_B' is not defined, evaluates to '0' [-Wundef]");
}

TEST(ParseTreeSpec, GccMulticharWarnsOnlyForMultiCharacterConstants)
{
    const std::string source = "int multiple = 'ab'; int escaped = '\\n';";
    heimdall::ParserOptions options;
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> warningOptions = {"-Wmultichar"};
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/multichar");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "multi-character character constant [-Wmultichar]");
    EXPECT_EQ(warning.Source().substr(warning.Diagnostics()[0].offset, 4), "'ab'");

    const std::vector<std::string> errorOptions = {"-Werror=multichar"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error.Diagnostics()[0].message,
              "multi-character character constant [-Werror=multichar]");
}

TEST(ParseTreeSpec, GccShiftCountNegativeWarnsByDefaultAndSupportsOverrides)
{
    const std::string source =
        "int invalid = 1 << -2; int parenthesized = 1 << (-2); int valid = 1 << 2;";
    const auto warning = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(warning.Diagnostics().size(), 2U);
    EXPECT_EQ(warning.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/shift-count-negative");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "left shift count is negative [-Wshift-count-negative]");
    EXPECT_EQ(warning.Source().substr(warning.Diagnostics()[0].offset, 1), "1");
    EXPECT_EQ(warning.Diagnostics()[1].code, "syntax/shift-count-negative");

    heimdall::ParserOptions disabled;
    const std::vector<std::string> disabledOptions = {"-Wno-shift-count-negative"};
    disabled.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, disabled).Diagnostics().empty());

    heimdall::ParserOptions errorOptions;
    const std::vector<std::string> errorArguments = {"-Werror=shift-count-negative"};
    errorOptions.ApplyGccWarningOptions(errorArguments);
    const auto error = heimdall::ParseTree::Parse(source, errorOptions);
    ASSERT_EQ(error.Diagnostics().size(), 2U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error.Diagnostics()[0].message,
              "left shift count is negative [-Werror=shift-count-negative]");
    EXPECT_EQ(error.Diagnostics()[1].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccShiftCountOverflowWarnsForLiteralCountsBeyondOperandWidth)
{
    const std::string source =
        "int invalid = 1 << 999999; int parenthesized = 1 << (999999); int valid = 1 << 2;";
    const auto warning = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(warning.Diagnostics().size(), 2U);
    EXPECT_EQ(warning.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Warning);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/shift-count-overflow");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "left shift count >= width of type [-Wshift-count-overflow]");
    EXPECT_EQ(warning.Diagnostics()[1].code, "syntax/shift-count-overflow");

    heimdall::ParserOptions disabled;
    const std::vector<std::string> disabledOptions = {"-Wno-shift-count-overflow"};
    disabled.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, disabled).Diagnostics().empty());

    heimdall::ParserOptions errorOptions;
    const std::vector<std::string> errorArguments = {"-Werror=shift-count-overflow"};
    errorOptions.ApplyGccWarningOptions(errorArguments);
    const auto error = heimdall::ParseTree::Parse(source, errorOptions);
    ASSERT_EQ(error.Diagnostics().size(), 2U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error.Diagnostics()[0].message,
              "left shift count >= width of type [-Werror=shift-count-overflow]");
    EXPECT_EQ(error.Diagnostics()[1].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccShiftNegativeValueRequiresItsOptionAndIgnoresUnsignedAndZero)
{
    const std::string source =
        "int a() { return (-1) << 2; } int b() { return -1 << 2; } "
        "int c() { return (-0) << 2; } int d() { return (-1u) << 2; }";
    const auto unconfigured = heimdall::ParseTree::Parse(source);
    EXPECT_TRUE(unconfigured.Diagnostics().empty());

    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wshift-negative-value"};
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(warning.Diagnostics().size(), 2U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/shift-negative-value");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "left shift of negative value [-Wshift-negative-value]");
    EXPECT_EQ(warning.Source().substr(warning.Diagnostics()[0].offset, 1), "(");
    EXPECT_EQ(warning.Source().substr(warning.Diagnostics()[1].offset, 1), "-");

    const std::vector<std::string> disabledOptions = {"-Wno-shift-negative-value"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=shift-negative-value"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 2U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error.Diagnostics()[0].message,
              "left shift of negative value [-Werror=shift-negative-value]");
}

TEST(ParseTreeSpec, GccCommentWarningFindsNestedStartsAndLineSplices)
{
    const std::string source =
        "int first; /* outer /* nested */ int second;\n"
        "int third; // continued \\" "\n"
        "int hidden;\n"
        "int visible;\n";
    EXPECT_TRUE(heimdall::ParseTree::Parse(source).Diagnostics().empty());

    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wall"};
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(warning.Diagnostics().size(), 2U);
    EXPECT_EQ(warning.Diagnostics()[0].message, "'/*' within comment [-Wcomment]");
    EXPECT_EQ(warning.Source().substr(warning.Diagnostics()[0].offset, 2), "/*");
    EXPECT_EQ(warning.Diagnostics()[1].message, "multi-line comment [-Wcomment]");
    EXPECT_EQ(warning.Source().substr(warning.Diagnostics()[1].offset, 2), "//");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-comment"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=comment"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 2U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error.Diagnostics()[0].message, "'/*' within comment [-Werror=comment]");
    EXPECT_EQ(error.Diagnostics()[1].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccTrigraphWarningIgnoresCommentsAndSupportsOverrides)
{
    const std::string trigraph = "?" "?=";
    const std::string source =
        "const char* value = \"?" "?=\"; /* ?" "?= */ // ?" "?=\n";
    const auto warning = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/trigraphs");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "trigraph '" + trigraph + "' ignored, use '-trigraphs' to enable [-Wtrigraphs]");
    EXPECT_EQ(warning.Source().substr(warning.Diagnostics()[0].offset, 3), trigraph);

    heimdall::ParserOptions options;
    const std::vector<std::string> disabledOptions = {"-Wno-trigraphs"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=trigraphs"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error.Diagnostics()[0].message,
              "trigraph '" + trigraph + "' ignored, use '-trigraphs' to enable [-Werror=trigraphs]");
}

TEST(ParseTreeSpec, GccSizeofPointerDivWarnsForPointerBasedLengthIdioms)
{
    const std::string source =
        "int count(int *pointer) {\n"
        "    int first = sizeof(pointer) / sizeof(*pointer);\n"
        "    int second = sizeof(pointer) / sizeof(pointer[0]);\n"
        "    int third = sizeof(pointer) / sizeof(int);\n"
        "    return first + second + third;\n"
        "}\n"
        "int arrayCount(int array[4]) { return sizeof(array) / sizeof(array[0]); }\n";
    const auto defaultTree = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(defaultTree.Diagnostics().size(), 1U);
    EXPECT_EQ(defaultTree.Diagnostics()[0].code, "syntax/sizeof-array-argument");

    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wall", "-Wno-sizeof-array-argument"};
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(warning.Diagnostics().size(), 3U);
    for (const auto& diagnostic : warning.Diagnostics())
    {
        EXPECT_EQ(diagnostic.severity, heimdall::GrammarDiagnosticSeverity::Warning);
        EXPECT_EQ(diagnostic.code, "syntax/sizeof-pointer-div");
        EXPECT_EQ(diagnostic.message,
                  "division 'sizeof (int*) / sizeof (int)' does not compute the number of array elements "
            "[-Wsizeof-pointer-div]");
        EXPECT_EQ(warning.Source().substr(diagnostic.offset, 1), "/");
    }

    const std::vector<std::string> disabledOptions = {
        "-Wall", "-Wno-sizeof-pointer-div", "-Wno-sizeof-array-argument"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {
        "-Werror=sizeof-pointer-div", "-Wno-sizeof-array-argument"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 3U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(error.Diagnostics()[0].message,
              "division 'sizeof (int*) / sizeof (int)' does not compute the number of array elements "
        "[-Werror=sizeof-pointer-div]");
}

TEST(ParseTreeSpec, GccSizeofArrayDivWarnsWhenDivisorTypeDiffersFromElementType)
{
    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wall"};
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(
        "int count() { int values[8]; return sizeof(values) / sizeof(short); }", options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].code, "syntax/sizeof-array-div");
    EXPECT_NE(tree.Diagnostics()[0].message.find("element type is 'int', not 'short'"),
              std::string::npos);

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-sizeof-array-div"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(
        "int count() { int values[8]; return sizeof(values) / sizeof(short); }", options)
        .Diagnostics()
        .empty());

    const std::vector<std::string> errorOptions = {"-Werror=sizeof-array-div"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto errorTree = heimdall::ParseTree::Parse(
        "int count() { int values[8]; return sizeof(values) / sizeof(short); }", options);
    ASSERT_EQ(errorTree.Diagnostics().size(), 1U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccMemsetTransposedArgsWarnsForNonzeroFillAndLiteralZeroLength)
{
    const std::string source =
        "#include <cstring>\n"
        "void f(char* data, int length) {\n"
        "    std::memset(data, 1, 0);\n"
        "    std::memset(data, 0, 0);\n"
        "    std::memset(data, length, 0);\n"
        "}\n";
    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wall"};
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    for (const auto& diagnostic : tree.Diagnostics())
    {
        EXPECT_EQ(diagnostic.code, "syntax/memset-transposed-args");
        EXPECT_NE(diagnostic.message.find("constant zero length parameter"), std::string::npos);
        EXPECT_EQ(tree.Source().substr(diagnostic.offset, 6), "memset");
    }

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-memset-transposed-args"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=memset-transposed-args"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto errorTree = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(errorTree.Diagnostics().size(), 2U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccMemsetEltSizeWarnsWhenElementCountIsUsedAsByteLength)
{
    const std::string source =
        "#include <cstring>\n"
        "void f() {\n"
        "    int values[4];\n"
        "    std::memset(values, 0, 4);\n"
        "    char bytes[4];\n"
        "    std::memset(bytes, 0, 4);\n"
        "    unsigned char octets[4];\n"
        "    std::memset(octets, 0, 4);\n"
        "    int correct[4];\n"
        "    std::memset(correct, 0, sizeof(correct));\n"
        "}\n";
    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wall"};
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].code, "syntax/memset-elt-size");
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "'memset' used with length equal to number of elements without multiplication by "
        "element size [-Wmemset-elt-size]");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-memset-elt-size"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=memset-elt-size"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto errorTree = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(errorTree.Diagnostics().size(), 1U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccSizeofPointerMemaccessWarnsWhenSizeMatchesDestinationExpression)
{
    const std::string source =
        "#include <cstring>\n"
        "void f(int* destination, int* source, int value) {\n"
        "    std::memset(destination, 0, sizeof(destination));\n"
        "    std::memcpy(destination, source, sizeof(destination));\n"
        "    std::memcpy(&value, source, sizeof(&value));\n"
        "}\n"
        "void g(char* destination, const char* source) {\n"
        "    std::strncpy(destination, source, sizeof(destination));\n"
        "    std::strncat(destination, source, sizeof(destination));\n"
        "}\n"
        "void h(int* destination) {\n"
        "    int values[4];\n"
        "    std::memset(values, 0, sizeof(values));\n"
        "    destination[0] = 0;\n"
        "}\n";
    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wall"};
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 5U);
    for (const auto& diagnostic : tree.Diagnostics())
    {
        EXPECT_EQ(diagnostic.code, "syntax/sizeof-pointer-memaccess");
        EXPECT_NE(diagnostic.message.find("same expression as the destination"), std::string::npos);
        EXPECT_EQ(tree.Source().substr(diagnostic.offset, 6), "sizeof");
    }

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-sizeof-pointer-memaccess"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=sizeof-pointer-memaccess"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto errorTree = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(errorTree.Diagnostics().size(), 5U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccSizeofArrayArgumentWarnsByDefaultOnlyInsideFunctionDefinition)
{
    const std::string source =
        "void f(int values[4]) { auto count = sizeof(values); }\n"
        "void g(char data[]) { auto count = sizeof data; }\n"
        "void h(int* pointer) { auto count = sizeof(pointer); }\n"
        "void declaration(int values[4]);\n";
    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    EXPECT_EQ(tree.Diagnostics()[0].code, "syntax/sizeof-array-argument");
    EXPECT_NE(tree.Diagnostics()[0].message.find("'values' will return size of 'int*'"),
              std::string::npos);
    EXPECT_EQ(tree.Diagnostics()[1].code, "syntax/sizeof-array-argument");
    EXPECT_NE(tree.Diagnostics()[1].message.find("'data' will return size of 'char*'"),
              std::string::npos);

    heimdall::ParserOptions options;
    const std::vector<std::string> disabledOptions = {"-Wno-sizeof-array-argument"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=sizeof-array-argument"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto errorTree = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(errorTree.Diagnostics().size(), 2U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccArrayCompareWarnsForArrayOperandsInCpp20)
{
    const std::string source =
        "int compare() {\n"
        "    int left[4];\n"
        "    int right[4];\n"
        "    return (left == right) || (left < right);\n"
        "}\n"
        "bool pointerParameters(int left[4], int right[4]) { return left == right; }\n";
    heimdall::ParserOptions options;
    const std::vector<std::string> warningOptions = {"-Wall"};
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    for (const auto& diagnostic : tree.Diagnostics())
    {
        EXPECT_EQ(diagnostic.code, "syntax/array-compare");
        EXPECT_EQ(diagnostic.message,
                  "comparison between two arrays is deprecated in C++20 [-Warray-compare]");
        EXPECT_TRUE(tree.Source().substr(diagnostic.offset, 2) == "==" ||
            tree.Source().substr(diagnostic.offset, 1) == "<");
    }

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-array-compare"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=array-compare"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto errorTree = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(errorTree.Diagnostics().size(), 2U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, WarnsWhenXorLooksLikeExponentiation)
{
    const std::string source = "int a = 2U ^ 8; int b = 10 ^ 6; int c = 3 ^ 4; int d = 0x2 ^ 8;";
    const auto tree = heimdall::ParseTree::Parse(source);

    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "result of '2^8' is 10; did you mean '1 << 8' (256)? [-Wxor-used-as-pow]");
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "result of '10^6' is 12; did you mean '1e6' (1000000)? [-Wxor-used-as-pow]");

    heimdall::ParserOptions options;
    const std::vector<std::string> disabledOptions = {"-Wno-xor-used-as-pow"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=xor-used-as-pow"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto errorTree = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(errorTree.Diagnostics().size(), 2U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(errorTree.Diagnostics()[0].message,
              "result of '2^8' is 10; did you mean '1 << 8' (256)? "
        "[-Werror=xor-used-as-pow]");
}

TEST(ParseTreeSpec, WallWarnsWhenBitwiseNotIsAppliedToBoolean)
{
    const std::string source =
        "void f(bool value, int count) { bool a = ~value; int b = ~count; (void)a; (void)b; }";
    const std::vector<std::string> wallOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(wallOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "'~' on an expression of type 'bool' [-Wbool-operation]");
    EXPECT_EQ(tree.Diagnostics()[0].code, "syntax/bool-operation");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-bool-operation"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=bool-operation"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto errorTree = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(errorTree.Diagnostics().size(), 1U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, WallWarnsAboutPessimizingMovesInReturnStatements)
{
    const std::string source =
        "struct MoveType {}; "
        "MoveType local() { MoveType value; return std::move(value); } "
        "MoveType parameter(MoveType value) { return std::move(value); } "
        "MoveType temporary() { return std::move(MoveType{}); } "
        "MoveType plain() { MoveType value; return value; }";
    const std::vector<std::string> wallOptions = {"-Wall"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(wallOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "moving a local object in a return statement prevents copy elision [-Wpessimizing-move]");
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "moving a temporary object prevents copy elision [-Wpessimizing-move]");
    EXPECT_EQ(tree.Diagnostics()[0].code, "syntax/pessimizing-move");

    const std::vector<std::string> disabledOptions = {"-Wall", "-Wno-pessimizing-move"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {"-Werror=pessimizing-move"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto errorTree = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(errorTree.Diagnostics().size(), 2U);
    EXPECT_EQ(errorTree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, ExtraWarnsAboutRedundantMoveFromAByValueParameter)
{
    const std::string source =
        "namespace std { template<class T> T&& move(T& value); } "
        "struct Item {}; Item f(Item value) { return std::move(value); }";
    const std::vector<std::string> warningOptions = {"-Wall", "-Wextra"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto warning = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(warning.Diagnostics().size(), 1U);
    EXPECT_EQ(warning.Diagnostics()[0].code, "syntax/redundant-move");
    EXPECT_EQ(warning.Diagnostics()[0].message,
              "redundant move in return statement [-Wredundant-move]");

    const std::vector<std::string> disabledOptions = {
        "-Wall", "-Wextra", "-Wno-redundant-move"};
    options.ApplyGccWarningOptions(disabledOptions);
    EXPECT_TRUE(heimdall::ParseTree::Parse(source, options).Diagnostics().empty());

    const std::vector<std::string> errorOptions = {
        "-Wall", "-Wextra", "-Werror=redundant-move"};
    options.ApplyGccWarningOptions(errorOptions);
    const auto error = heimdall::ParseTree::Parse(source, options);
    ASSERT_EQ(error.Diagnostics().size(), 1U);
    EXPECT_EQ(error.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
}

TEST(ParseTreeSpec, GccErrorLogicalOpEnablesAndPromotesWarning)
{
    const std::string source = "int f(int a) { if (a && a) return 1; }";
    const std::vector<std::string> warningOptions = {"-Werror=logical-op"};
    heimdall::ParserOptions options;
    options.ApplyGccWarningOptions(warningOptions);
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 1U);
    EXPECT_EQ(tree.Diagnostics()[0].severity, heimdall::GrammarDiagnosticSeverity::Error);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "logical 'and' of equal expressions [-Werror=logical-op]");
}

TEST(ParseTreeSpec, ParenthesizedSingleLogicalOperandSuppressesLogicalOpWarning)
{
    const std::string source = "int f(int a) { if (a && (a)) return 1; }";
    heimdall::ParserOptions options;
    options.warnLogicalOp = true;
    const auto tree = heimdall::ParseTree::Parse(source, options);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, ReportsLogicalOpInInitializersAndReturnExpressions)
{
    const std::string source =
        "bool f(bool value) { bool repeated = value && value; "
        "return value || value; }";
    heimdall::ParserOptions options;
    options.warnLogicalOp = true;
    const auto tree = heimdall::ParseTree::Parse(source, options);

    ASSERT_EQ(tree.Diagnostics().size(), 2U);
    EXPECT_EQ(tree.Diagnostics()[0].message,
              "logical 'and' of equal expressions [-Wlogical-op]");
    EXPECT_EQ(tree.Diagnostics()[1].message,
              "logical 'or' of equal expressions [-Wlogical-op]");
}

TEST(ParseTreeSpec, AcceptsLocalStructDefinitionWithDirectInitDeclarator)
{
    constexpr std::string_view source =
        "void run(Token job_stop)\n"
        "{\n"
        "    struct Scope\n"
        "    {\n"
        "        RequestContext context;\n"
        "        Scope(std::stop_token stop)\n"
        "        {\n"
        "            context.stop = std::move(stop);\n"
        "            t_context = &context;\n"
        "        }\n"
        "        ~Scope()\n"
        "        {\n"
        "            t_context = nullptr;\n"
        "        }\n"
        "    } scope(job_stop);\n"
        "}\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, AcceptsLocalStructWithBaseClauseAndDeclarator)
{
    constexpr std::string_view source =
        "void run()\n"
        "{\n"
        "    struct Local final : Base { int x; } value{};\n"
        "}\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, ReportsMissingCommaBetweenParameters)
{
    constexpr std::string_view source = "int sum(int left int right);\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(tree.Diagnostics().size(), 1);
    EXPECT_EQ(tree.Diagnostics()[0].message, "expected ',' before 'int'");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("int right"));
}

TEST(ParseTreeSpec, ReportsMissingSemicolonAfterFunctionDeclaration)
{
    constexpr std::string_view source =
        "void first()\n"
        "int second();\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(tree.Diagnostics().size(), 1);
    EXPECT_EQ(tree.Diagnostics()[0].message, "expected ';' before 'int'");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("int second"));
}

TEST(ParseTreeSpec, ReportsMissingCommaBetweenEnumerators)
{
    constexpr std::string_view source =
        "enum class Command\n"
        "{\n"
        "    Lint,\n"
        "    Check\n"
        "    Format,\n"
        "    Parse\n"
        "};\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    ASSERT_EQ(tree.Diagnostics().size(), 1);
    EXPECT_EQ(tree.Diagnostics()[0].message, "expected ',' before 'Format'");
    EXPECT_EQ(tree.Diagnostics()[0].offset, source.find("Format"));
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Enumerator), 4);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclaredName), 4);
}

TEST(ParseTreeSpec, ParsesCastsNewExpressionsAndLiteralFormsWithoutMissingSemicolonNoise)
{
    const auto tree = heimdall::ParseTree::Parse(
        "struct Scale\n"
        "{\n"
        "    int ratio = (int)1.5;\n"
        "    int* blob = (int*)0;\n"
        "    void* token = (void*)blob;\n"
        "    unsigned count = 16u;\n"
        "    const char* text = \"ab\" \"cd\";\n"
        "    int* slots = new int[2];\n"
        "    void paint() const;\n"
        "    void reset() noexcept;\n"
        "};\n"
        "int f()\n"
        "{\n"
        "    int ratio = (int)1.5;\n"
        "    delete[] ratio;\n"
        "    return ratio;\n"
        "}\n");
    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, ParsesUsingInsideBodiesAsUsingDeclarationNotAVariable)
{
    constexpr std::string_view source =
        "void f() { using namespace a; using a::b; using T = int; T value = 1; }\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::UsingDeclaration), 3);
    // Only `value` is a declared name: neither `namespace` nor `b` is.
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclaredName), 2); // `f` and `value`
}

TEST(ParseTreeSpec, AccessSpecifierIsALabelNotADeclaration)
{
    // `private:` used to parse as a declaration whose bit-field width swallowed
    // the next member, hiding it from navigation and completion.
    constexpr std::string_view source =
        "class A {\n"
        "public:\n"
        "    void run();\n"
        "private:\n"
        "    static int helper(int a) noexcept;\n"
        "protected:\n"
        "    int value;\n"
        "};\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::AccessSpecifier), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::BitfieldSuffix), 0);
    // Every member is its own declaration with its own declared name.
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 2);
    std::size_t names = 0;
    for (const auto& node : TestNodes(tree))
    {
        if (node.kind != heimdall::GrammarKind::DeclaredName)
        {
            continue;
        }

        const auto text = tree.Text(tree.Tokens()[node.first_token]);
        names += text == "run" || text == "helper" || text == "value";
    }

    EXPECT_EQ(names, 3u);
}

TEST(ParseTreeSpec, ScopeQualifierAndBitfieldAreNotAccessSpecifiers)
{
    constexpr std::string_view source =
        "struct S {\n"
        "    unsigned flag : 1;\n"
        "    int x = ns::value;\n"
        "};\n";
    const auto tree = heimdall::ParseTree::Parse(source);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::AccessSpecifier), 0);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::BitfieldSuffix), 1);
}

TEST(ParseTreeSpec, UnnamedConstQualifiedPointerParametersAreNotMissingCommas)
{
    // `const A::B *` without a parameter name used to parse `const` as the
    // declared name and report "expected ',' before 'A'".
    for (const std::string_view source :
        {
            "void f(int, const A::B *);\n",
            "void f(ParseTree &, const A &, std::stop_token, const B::C *);\n",
            "void f(const A::B &, volatile ns::T *, const C * const *);\n",
            "class P { friend void detail::ParseWithGrammar(ParseTree &, const PreprocessorResult "
            "&,\n"
            "    std::stop_token, const Preprocessor::MacroMap *); };\n",
    })
    {
        const auto tree = heimdall::ParseTree::Parse(source);
        EXPECT_TRUE(tree.Diagnostics().empty()) << source << tree.Diagnostics().front().message;
        for (const auto& node : TestNodes(tree))
        {
            if (node.kind != heimdall::GrammarKind::DeclaredName)
            {
                continue;
            }

            EXPECT_NE(tree.Text(tree.Tokens()[node.first_token]), "const") << source;
        }
    }
}

TEST(ParseTreeSpec, SoaColumnsRemainConsistent)
{
    const auto tree = heimdall::ParseTree::Parse(
        "#include <vector>\nnamespace n { struct S { int v; }; int f(int a) { return a; } }\n");
    const auto& soa = tree.NodesSoA();
    const auto& aos = TestNodes(tree);
    ASSERT_EQ(soa.size(), aos.size());
    ASSERT_FALSE(soa.empty());
    ASSERT_EQ(soa.kind.size(), soa.parent.size());
    ASSERT_EQ(soa.first_token.size(), soa.subtree_end.size());
    for (std::size_t i = 0; i < soa.size(); ++i)
    {
        EXPECT_EQ(soa.Kind(i), aos[i].kind);
        EXPECT_EQ(soa.FirstToken(i), aos[i].first_token);
        EXPECT_EQ(soa.TokenCount(i), aos[i].token_count);
        EXPECT_EQ(soa.Parent(i), aos[i].parent);
        EXPECT_EQ(soa.SubtreeEnd(i), aos[i].subtree_end);
        const auto view = soa[i];
        EXPECT_EQ(view.GetKind(), aos[i].kind);
        EXPECT_EQ(view.GetFirstToken(), aos[i].first_token);
        EXPECT_EQ(view.GetTokenCount(), aos[i].token_count);
        EXPECT_EQ(view.GetParent(), aos[i].parent);
        EXPECT_EQ(view.GetSubtreeEnd(), aos[i].subtree_end);
    }
}

TEST(ParseTreeSpec, AuxiliaryTokenIndicesMatchTokenKinds)
{
    const auto tree = heimdall::ParseTree::Parse(
        "#define A 1\n#include <vector>\nint x = A; // note\n#if 0\n#endif\n");
    const auto& tokens = tree.Tokens();
    ASSERT_EQ(tree.TokenKindMask().size(), tokens.size());

    std::vector<std::uint32_t> identifiers;
    for (std::size_t i = 0; i < tokens.size(); ++i)
    {
        const auto kind = tokens[i].kind;
        const bool trivia =
            kind == heimdall::TokenKind::Whitespace || kind == heimdall::TokenKind::LineComment ||
            kind == heimdall::TokenKind::BlockComment;
        EXPECT_EQ(tree.TokenKindMask()[i], trivia ? 1 : 0) << "token " << i;
        if (kind == heimdall::TokenKind::Identifier)
        {
            identifiers.push_back(static_cast<std::uint32_t>(i));
        }
    }

    EXPECT_EQ(tree.IdentifierTokens(), identifiers);

    // Every directive token lies inside some directive; every token inside a
    // directive is listed, in ascending order.
    std::vector<std::uint32_t> expected;
    for (const auto& directive : tree.Directives())
    {
        for (std::size_t i = 0; i < tokens.size(); ++i)
        {
            if (tokens[i].offset >= directive.offset &&
                tokens[i].offset + tokens[i].length <= directive.offset + directive.length)
            {
                expected.push_back(static_cast<std::uint32_t>(i));
            }
        }
    }

    EXPECT_FALSE(expected.empty());
    EXPECT_EQ(tree.DirectiveTokens(), expected);
}

TEST(ParseTreeSpec, ParsesLanguageLinkageSpecifications)
{
    const auto tree = heimdall::ParseTree::Parse(
        "extern \"C\" {\n"
        "    void foo();\n"
        "    int bar();\n"
        "}\n"
        "extern \"C++\" {\n"
        "    void baz();\n"
        "}\n");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::LanguageLinkageSpec), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 3);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclaredName), 3);
}

TEST(ParseTreeSpec, ParsesLanguageLinkageWithNestedDeclarations)
{
    const auto tree = heimdall::ParseTree::Parse(
        "extern \"C\" {\n"
        "    struct S { int x; };\n"
        "    int value = 42;\n"
        "    void func(int param);\n"
        "}\n");
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::LanguageLinkageSpec), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RecordDefinition), 1);
    // struct S {} is both a RecordDefinition and a Declaration; int value is a Declaration
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Declaration), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclaredName), 4); // S, value, func, param
}

// ---- names: types, values, casts -----------------------------------------------------

namespace
{

    class FakeTypeNames final : public heimdall::TypeNameOracle
    {
    public:
        FakeTypeNames(std::initializer_list<std::string_view> names,
            std::uint64_t fingerprint = 1) : m_names(names),
            m_fingerprint(fingerprint) {}

        bool IsType(std::string_view name) const noexcept override
        {
            return std::find(m_names.begin(), m_names.end(), name) != m_names.end();
        }

        std::uint64_t Fingerprint() const noexcept override
        {
            return m_fingerprint;
        }

    private:
        std::vector<std::string_view> m_names;
        std::uint64_t m_fingerprint;
    };

    heimdall::ParseTree ParseWith(
        std::string_view source,
        std::shared_ptr<const heimdall::TypeNameOracle> names = {})
    {
        heimdall::ParserOptions options;
        options.type_names = std::move(names);
        return heimdall::ParseTree::Parse(source, options);
    }

} // namespace

TEST(ParseTreeSpec, ProductOfVariablesIsNotADeclaration)
{
    const auto tree = ParseWith("void f(int a, int b) { a * b; }\n");
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ExpressionStatement), 1);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclarationStatement), 0);

    const auto locals = ParseWith("void f() { int a = 1; int b = 2; a * b; a & b; }\n");
    EXPECT_EQ(Count(locals, heimdall::GrammarKind::DeclarationStatement), 2);
    EXPECT_EQ(Count(locals, heimdall::GrammarKind::ExpressionStatement), 2);
}

TEST(ParseTreeSpec, UnknownOrTypeNamesKeepTheDeclarationReading)
{
    // Nothing is known about `Foo`: the shape-based reading is unchanged.
    EXPECT_EQ(
        Count(ParseWith("void f() { Foo * p; }\n"), heimdall::GrammarKind::DeclarationStatement),
        1);
    EXPECT_EQ(Count(ParseWith("struct Foo {};\nvoid f() { Foo * p; Foo & r = *p; }\n"),
                    heimdall::GrammarKind::DeclarationStatement),
        2);
}

TEST(ParseTreeSpec, ABlockScopedValueShadowsAType)
{
    const std::string_view source =
        "struct T {};\n"
        "void f(int x) {\n"
        "    T * a;\n"                // declaration: T is the struct
        "    { int T = 2; T * x; }\n" // product: the local T hides the struct
        "    T * b;\n"                // declaration again after the block
        "}\n";
    const auto tree = ParseWith(source);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclarationStatement),
              3); // `T * a`, `int T`, `T * b`
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ExpressionStatement), 1);
}

TEST(ParseTreeSpec, ForLoopVariablesAreVisibleInTheBodyOnly)
{
    const auto tree = ParseWith("void f() { for (int i = 0; i < 3; ++i) { i * i; } }\n");
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ExpressionStatement), 1 + 0);
}

TEST(ParseTreeSpec, ParsesCastsOnlyWhenTheTypeIsKnown)
{
    const std::string_view source =
        "struct Foo { int v; };\n"
        "void f(void *p, double d) {\n"
        "    auto a = (Foo*)p;\n"
        "    auto b = (int)d;\n"
        "    auto c = (unsigned long)d + 1;\n"
        "    auto e = (Unknown*)p;\n"
        "    auto g = (d);\n"
        "}\n";
    const auto tree = ParseWith(source);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CastExpression), 3);
    // The unknown one keeps the old reading: a parenthesized expression.
    EXPECT_GE(Count(tree, heimdall::GrammarKind::ParenthesizedExpression), 2);
}

TEST(ParseTreeSpec, CastsAreNotMistakenForParenthesizedProducts)
{
    // `(x) * y` with a variable `x` is a product, even if `x` shares a name with a type elsewhere.
    const auto tree =
        ParseWith("struct x {};\nvoid f() { int x = 1; int y = 2; int z = (x) * y; }\n");
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CastExpression), 0);
}

TEST(ParseTreeSpec, HeaderTypeNamesComeFromTheOracle)
{
    const std::string_view source = "void f(void *p) { auto w = (Widget*)p; Widget * q; }\n";
    EXPECT_EQ(Count(ParseWith(source), heimdall::GrammarKind::CastExpression), 0);

    const auto known = ParseWith(
        source,
        std::make_shared<FakeTypeNames>(std::initializer_list<std::string_view> {"Widget"}));
    EXPECT_EQ(Count(known, heimdall::GrammarKind::CastExpression), 1);
    // The cast holds its type and its operand.
    const auto nodes = TestNodes(known);
    for (std::size_t n = 0; n < nodes.size(); ++n)
    {
        if (nodes[n].kind == heimdall::GrammarKind::CastExpression)
        {
            const auto children = known.Children(n);
            ASSERT_EQ(children.size(), 2u);
            EXPECT_EQ(nodes[children[0]].kind, heimdall::GrammarKind::TypeSpecifier);
            EXPECT_EQ(nodes[children[1]].kind, heimdall::GrammarKind::IdentifierExpression);
        }
    }
}

TEST(ParseTreeSpec, AVariableOfTheFileHidesAHeaderType)
{
    const auto names =
        std::make_shared<FakeTypeNames>(std::initializer_list<std::string_view> {"count"});
    const auto tree =
        ParseWith("void f(int count, int n) { auto a = (count) - n; count * n; }\n", names);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::CastExpression), 0);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclarationStatement), 1); // only `auto a`
}

TEST(ParseTreeSpec, ReusedItemsAreReparsedWhenTheKnownNamesChange)
{
    const std::string first = "struct A {};\nvoid f(void *p) { auto x = (A*)p; }\n";
    auto owned = std::make_shared<std::string>(first);
    heimdall::ParseTree previous = heimdall::ParseTree::Parse(*owned, {});
    previous.HoldSource(owned);
    ASSERT_EQ(Count(previous, heimdall::GrammarKind::CastExpression), 1);

    // `A` stops being a type: the unchanged second item must not be copied as is.
    std::string edited = first;
    edited.replace(edited.find("A {}"), 1, "B");
    const heimdall::ParseReuse reuse
    {
        &previous, edited.find("B {}"), 1, 1
    };
    const auto incremental = heimdall::ParseTree::Parse(edited, {}, {}, nullptr, &reuse);
    EXPECT_EQ(Count(incremental, heimdall::GrammarKind::CastExpression), 0);
    EXPECT_EQ(Count(incremental, heimdall::GrammarKind::CastExpression),
              Count(heimdall::ParseTree::Parse(edited, {}), heimdall::GrammarKind::CastExpression));

    // An edit that leaves the names alone still reuses the items.
    std::string touched = first;
    touched.replace(touched.find("auto x"), 4, "auto");
    touched.insert(touched.find("void f"), "int unrelated;\n");
    const heimdall::ParseReuse reuse_unrelated
    {
        &previous, touched.find("int unrelated"), 0, 15
    };
    const auto kept = heimdall::ParseTree::Parse(touched, {}, {}, nullptr, &reuse_unrelated);
    EXPECT_EQ(Count(kept, heimdall::GrammarKind::CastExpression), 1);
}

TEST(ParseTreeSpec, ConstructorDefinitionsDoNotHideTheirClassName)
{
    // `Widget::Widget` names a function, but `Widget w(1);` still declares a Widget.
    const auto tree = ParseWith("struct Widget { Widget(int); };\n"
        "Widget::Widget(int) {}\n"
        "void use() { Widget w(1); Widget * p = nullptr; }\n");
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclarationStatement), 2);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::ExpressionStatement), 0);
}

TEST(ParseTreeSpec, AlignasSpecifiesDeclarationsAtEveryScope)
{
    constexpr std::string_view source =
        "struct S {\n"
        "    alignas(alignof(std::max_align_t)) std::array<std::byte, 16> m_scratch_buffer;\n"
        "    [[maybe_unused]] alignas(4) int b;\n"
        "};\n"
        "alignas(16) static int g;\n"
        "alignas(S) char storage[sizeof(S)];\n"
        "void f() {\n"
        "    alignas(32) float v[8];\n"
        "    alignas(alignof(long)) int local = alignof(int) + 1;\n"
        "}\n";
    const auto tree = heimdall::ParseTree::Parse(source, heimdall::CppStandard::Cpp20);
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::DeclarationStatement), 2);
    EXPECT_GE(Count(tree, heimdall::GrammarKind::AttributeSpecifier), 5);
}

TEST(ParseTreeSpec, AlignasOnRecordKeepsItsName)
{
    constexpr std::string_view source = "struct alignas(16) A { int x; };\nA a;\n";
    const auto tree = heimdall::ParseTree::Parse(source, heimdall::CppStandard::Cpp20);
    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::RecordDefinition), 1);
}

TEST(ParseTreeSpec, FileLocalDecorationMacroDoesNotBreakDeclarations)
{
    constexpr std::string_view source =
        "#define STBIDEF extern\n"
        "#include <stdio.h>\n"
        "STBIDEF int stbi_is_16_bit_from_file(FILE *f);\n"
        "STBIDEF void stbi_hdr_to_ldr_gamma(float gamma);\n";

    const auto tree = heimdall::ParseTree::Parse(source);
    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, IfConstexprAndIfConstevalParseWithoutDiagnostics)
{
    const auto tree = heimdall::ParseTree::Parse(
        "int f()\n{\n"
        "    if constexpr (sizeof(void*) == 8)\n    {\n        return 1;\n    }\n    else\n    {\n "
        "       return 2;\n    }\n"
        "}\n"
        "int g()\n{\n"
        "    if consteval { return 1; }\n"
        "    if !consteval { return 2; }\n"
        "    if constexpr (sizeof(int) == 4) return 3;\n"
        "    return 0;\n"
        "}\n");
    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, InlineNamespaceIsANamespaceDefinition)
{
    constexpr std::string_view source = "inline namespace v1 { void Stable(); }\n"
        "namespace outer { inline namespace v2 { int Value; } }\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_EQ(Count(tree, heimdall::GrammarKind::NamespaceDefinition), 3);
    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, PreCancelledParseDoesNotAllocateTokens)
{
    std::stop_source stop;
    stop.request_stop();
    const auto source = std::make_shared<const std::string>(100000, 'a');

    const auto tree = heimdall::ParseTree::ParseSnapshot(source, {}, stop.get_token());

    EXPECT_TRUE(tree.Cancelled());
    EXPECT_EQ(tree.Tokens().capacity(), 0u);
}

TEST(ParseTreeSpec, ConcurrentCompatibilityReadersSeeTheSameCompleteNodes)
{
    const auto tree = heimdall::ParseTree::Parse("int One() { return 1; } int Two;");
    std::vector<std::future<std::size_t>> readers;

    for (int i = 0; i < 16; ++i)
    {
        readers.push_back(std::async(std::launch::async,[&]
            {
                return TestNodes(tree).size();
            }));
    }

    for (auto& reader : readers)
    {
        EXPECT_EQ(reader.get(), tree.NodesSoA().size());
    }
}

TEST(ParseTreeSpec, DeepExpressionProducesAnErrorInsteadOfExhaustingTheStack)
{
    constexpr std::size_t kDepth = 2000;
    const auto source = "int Deep() { return " + std::string(kDepth, '(') + "1" +
        std::string(kDepth, ')') + "; } int Tail;";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_FALSE(tree.Cancelled());
    EXPECT_TRUE(std::any_of(tree.Diagnostics().begin(), tree.Diagnostics().end(),
                            [](const auto& diagnostic)
        {
            return diagnostic.message == "maximum grammar nesting exceeded";
        }));
    EXPECT_FALSE(tree.NodesSoA().empty());
}

namespace
{
    std::vector<std::string> DeclaredNames(const heimdall::ParseTree& tree)
    {
        std::vector<std::string> names;
        for (const auto& node : TestNodes(tree))
        {
            if (node.kind == heimdall::GrammarKind::DeclaredName)
            {
                names.emplace_back(tree.Text(tree.Tokens()[node.first_token]));
            }
        }

        return names;
    }
}

TEST(ParseTreeSpec, EveryDeclaratorAfterASharedSpecifierDeclaresAName)
{
    constexpr std::string_view source = "int a = 1, *b = &a, c[3], d{4};\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(DeclaredNames(tree), (std::vector<std::string> {"a", "b", "c", "d"}));
}

TEST(ParseTreeSpec, ExplicitObjectParameterDeclaresItsName)
{
    constexpr std::string_view source =
        "struct A {\n"
        "    void foo(this A& self, int arg);\n"
        "    void bar(this auto&& self);\n"
        "};\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(DeclaredNames(tree),
              (std::vector<std::string> {"foo", "self", "arg", "bar", "self"}));
}

TEST(ParseTreeSpec, UnnamedTemplateParametersAreNotUndeclaredNames)
{
    constexpr std::string_view source =
        "template <typename>\nstruct A;\ntemplate <class>\nclass B;\ntemplate <size_t>\nstruct C;\n"
        "template <int>\nstruct D;\ntemplate <auto>\nstruct E;\ntemplate <typename, int N>\nstruct F {};\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, AliasWithParenthesesInTemplateArgumentsIsNotAFunctionDeclaration)
{
    constexpr std::string_view source =
        "using A = typename std::conditional<sizeof(T) != 0, int, void>::type;\n"
        "using B = X<(1 > 0), decltype(f())>::type;\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::UsingDeclaration), 2u);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDeclaration), 0u);
}

TEST(ParseTreeSpec, TrailingReturnTypeMayStartWithTypenameOrAnElaboratedSpecifier)
{
    constexpr std::string_view source =
        "template <typename C>\nauto F(C*) -> typename std::is_same<int, decltype(g())>::type;\n"
        "auto G() -> struct S;\nauto H() -> const struct S*;\n"
        "struct K\n{\n    auto M() const -> typename std::vector<int>::value_type;\n};\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
}

TEST(ParseTreeSpec, ConditionalDirectivesBetweenConstructorInitializersAreSkipped)
{
    constexpr std::string_view source =
        "struct T\n{\n    T() : a_(0),\n#ifdef FOO\n          b_(1),\n#endif\n          c_(2)\n"
        "    {\n    }\n    int a_, b_, c_;\n};\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1u);
}

TEST(ParseTreeSpec, ParenthesesInsideTemplateArgumentsDoNotMakeAVariableAFunction)
{
    constexpr std::string_view source =
        "constexpr std::array<int, static_cast<std::size_t>(E::Count)> kNames = {1, 2};\n"
        "std::array<int, f(1)> k{1};\nint real(int a) { return a; }\n";

    const auto tree = heimdall::ParseTree::Parse(source);

    EXPECT_TRUE(tree.Diagnostics().empty());
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::FunctionDefinition), 1u);
    EXPECT_EQ(Count(tree, heimdall::GrammarKind::Error), 0u);
}

TEST(ParseTreeSpec, ParsesNewArrayWithCompoundBuiltinType)
{
    for (const std::string_view type :
        {
            "unsigned int", "signed int", "unsigned long long", "long double"
    })
    {
        const std::string source = "void Test() { target = new " + std::string(type) + "[count()]; after = 1; }";

        const auto tree = heimdall::ParseTree::Parse(source);

        EXPECT_TRUE(tree.Diagnostics().empty()) << type;
        EXPECT_EQ(Count(tree, heimdall::GrammarKind::ExpressionStatement), 2u);
        EXPECT_EQ(Count(tree, heimdall::GrammarKind::SubscriptExpression), 1u);
        EXPECT_EQ(Count(tree, heimdall::GrammarKind::CallExpression), 1u);
    }
}

TEST(ParseTreeSpec, ParsesTypedefRecordsWithAliases)
{
    for (const std::string_view source :
        {
            "typedef enum { A, B } Name; int after;",
            "typedef enum Kind { K1, K2 } Kind; Kind value;",
            "typedef struct { int x; } Anon; Anon value;",
            "typedef struct Named { int x; } Named; Named value;",
            "typedef union { int i; float f; } Choice; Choice value;"
    })
    {
        const auto tree = heimdall::ParseTree::Parse(source);

        EXPECT_TRUE(tree.Diagnostics().empty()) << source;
        EXPECT_EQ(Count(tree, heimdall::GrammarKind::RecordDefinition), 1u) << source;
        // The alias plus members and the trailing declaration.
        EXPECT_GE(Count(tree, heimdall::GrammarKind::Declaration), 2u) << source;
        EXPECT_EQ(Count(tree, heimdall::GrammarKind::Error), 0u) << source;
    }
}
