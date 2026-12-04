#include "Pipeline.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_set>
#include <utility>

#include <Heimdall/AnalysisFeatures.hpp>
#include <Heimdall/Formatter.hpp>
#include <Heimdall/IncludeAnalyzer.hpp>
#include <Heimdall/LineTable.hpp>
#include <Heimdall/MacroEnvironment.hpp>
#include <Heimdall/MappedBuffer.hpp>
#include <Heimdall/ModuleUnit.hpp>
#include <Heimdall/RuleConfig.hpp>
#include <Heimdall/SemanticRules.hpp>
#include <Heimdall/Trace.hpp>

namespace heimdall::cli
{

	std::string_view GrammarKindName(heimdall::GrammarKind kind)
	{
		using heimdall::GrammarKind;
		switch (kind)
		{
		case GrammarKind::TranslationUnit:
			return "TranslationUnit";
		case GrammarKind::PreprocessorDirective:
			return "PreprocessorDirective";
		case GrammarKind::Declaration:
			return "Declaration";
		case GrammarKind::ParameterDeclaration:
			return "ParameterDeclaration";
		case GrammarKind::InitDeclarator:
			return "InitDeclarator";
		case GrammarKind::FunctionDefinition:
			return "FunctionDefinition";
		case GrammarKind::FunctionDeclaration:
			return "FunctionDeclaration";
		case GrammarKind::NamespaceDefinition:
			return "NamespaceDefinition";
		case GrammarKind::RecordDefinition:
			return "RecordDefinition";
		case GrammarKind::Enumerator:
			return "Enumerator";
		case GrammarKind::CompoundStatement:
			return "CompoundStatement";
		case GrammarKind::DeclarationStatement:
			return "DeclarationStatement";
		case GrammarKind::ExpressionStatement:
			return "ExpressionStatement";
		case GrammarKind::ReturnStatement:
			return "ReturnStatement";
		case GrammarKind::IfStatement:
			return "IfStatement";
		case GrammarKind::LoopStatement:
			return "LoopStatement";
		case GrammarKind::SwitchStatement:
			return "SwitchStatement";
		case GrammarKind::JumpStatement:
			return "JumpStatement";
		case GrammarKind::EmptyStatement:
			return "EmptyStatement";
		case GrammarKind::IdentifierExpression:
			return "IdentifierExpression";
		case GrammarKind::LiteralExpression:
			return "LiteralExpression";
		case GrammarKind::ParenthesizedExpression:
			return "ParenthesizedExpression";
		case GrammarKind::UnaryExpression:
			return "UnaryExpression";
		case GrammarKind::BinaryExpression:
			return "BinaryExpression";
		case GrammarKind::ConditionalExpression:
			return "ConditionalExpression";
		case GrammarKind::CallExpression:
			return "CallExpression";
		case GrammarKind::SubscriptExpression:
			return "SubscriptExpression";
		case GrammarKind::MemberExpression:
			return "MemberExpression";
		case GrammarKind::LambdaExpression:
			return "LambdaExpression";
		case GrammarKind::CaseLabel:
			return "CaseLabel";
		case GrammarKind::LabelStatement:
			return "LabelStatement";
		case GrammarKind::TryStatement:
			return "TryStatement";
		case GrammarKind::DoStatement:
			return "DoStatement";
		case GrammarKind::TemplateDeclaration:
			return "TemplateDeclaration";
		case GrammarKind::TemplateArgument:
			return "TemplateArgument";
		case GrammarKind::TemplateIdExpression:
			return "TemplateIdExpression";
		case GrammarKind::TypeSpecifier:
			return "TypeSpecifier";
		case GrammarKind::Declarator:
			return "Declarator";
		case GrammarKind::DeclaredName:
			return "DeclaredName";
		case GrammarKind::PointerOperator:
			return "PointerOperator";
		case GrammarKind::NestedNameSpecifier:
			return "NestedNameSpecifier";
		case GrammarKind::ArraySuffix:
			return "ArraySuffix";
		case GrammarKind::FunctionSuffix:
			return "FunctionSuffix";
		case GrammarKind::TrailingReturnType:
			return "TrailingReturnType";
		case GrammarKind::NoexceptSpecifier:
			return "NoexceptSpecifier";
		case GrammarKind::AttributeSpecifier:
			return "AttributeSpecifier";
		case GrammarKind::BitfieldSuffix:
			return "BitfieldSuffix";
		case GrammarKind::ModuleDeclaration:
			return "ModuleDeclaration";
		case GrammarKind::ImportDeclaration:
			return "ImportDeclaration";
		case GrammarKind::ExportDeclaration:
			return "ExportDeclaration";
		case GrammarKind::UsingDeclaration:
			return "UsingDeclaration";
		case GrammarKind::ConceptDefinition:
			return "ConceptDefinition";
		case GrammarKind::RequiresClause:
			return "RequiresClause";
		case GrammarKind::RequiresExpression:
			return "RequiresExpression";
		case GrammarKind::Requirement:
			return "Requirement";
		case GrammarKind::ErrorExpression:
			return "ErrorExpression";
		case GrammarKind::Error:
			return "Error";
		case GrammarKind::AccessSpecifier:
			return "AccessSpecifier";
		case GrammarKind::LanguageLinkageSpec:
			return "LanguageLinkageSpec";
		case GrammarKind::CastExpression:
			return "CastExpression";
		case GrammarKind::StaticAssertDeclaration:
			return "StaticAssertDeclaration";
		case GrammarKind::SpliceExpression:
			return "SpliceExpression";
		case GrammarKind::ConstevalBlock:
			return "ConstevalBlock";
		case GrammarKind::DecltypeSpecifier:
			return "DecltypeSpecifier";
		case GrammarKind::MacroInvocation:
			return "MacroInvocation";
		}

		return "Unknown";
	}

	std::string_view StandardName(heimdall::CppStandard standard)
	{
		switch (standard)
		{
		case heimdall::CppStandard::Cpp20:
			return "c++20";
		case heimdall::CppStandard::Cpp23:
			return "c++23";
		case heimdall::CppStandard::Cpp26:
			return "c++26";
		}

		return "c++20";
	}

	heimdall::ParserOptions ParserOptionsForFile(
		const std::filesystem::path& path,
		const Options& options,
		const heimdall::CompileDatabase* database,
		std::string_view source)
	{
		heimdall::ParserOptions parser_options;
		if (options.std_override)
		{
			parser_options.standard = options.standard;
		}

		if (database != nullptr)
		{
			if (const auto * command = database->FindOrNearest(path); command != nullptr)
			{
				parser_options.ApplyGccWarningOptions(command->arguments);
			}

			if (const auto * command = database->Find(path); command != nullptr)
			{
				if (!options.std_override)
				{
					parser_options.standard = command->standard;
				}

				// Shared ownership (one copy per file): the tree borrows it without
				// further copies, and -U undefines are honored here as well.
				auto macros = std::make_shared<heimdall::Preprocessor::MacroMap>(command->defines);
				for (const auto& name : command->undefines)
				{
					macros->erase(name);
				}

				parser_options.shared_macros = std::move(macros);
			}

			// Macros of every included header, `-D` and the compiler's builtins, with
			// function-like ones, so macro-heavy code parses as it compiles. Headers are not in
			// the database and borrow the flags of the nearest entry.
			if (const auto * command = database->FindOrNearest(path); command != nullptr)
			{
				heimdall::MacroEnvironmentOptions environmentOptions;
				heimdall::RuleOptions limits = options.rule_options;
				if (!options.rule_config_explicit)
				{
					if (auto found = heimdall::FindRuleOptions(path); found && *found)
					{
						limits = std::move(* *found);
					}
				}

				environmentOptions.maxIncludeDepth = limits.macro_max_include_depth;
				environmentOptions.maxMacros       = limits.macro_max_macros;
				HEIMDALL_TRACE_SCOPE(Macro, "PrepareMacroEnvironment");
				parser_options.macro_resolver =
					std::make_shared<heimdall::MacroEnvironmentResolver>(
					std::make_shared<const heimdall::MacroEnvironment>(
					heimdall::MacroEnvironment::Build(path, source, command,
					environmentOptions)));
			}
		}

		return parser_options;
	}

	std::vector<SyntaxDiagnostic> ToSyntaxDiagnostics(
		std::string_view source,
		const std::vector<heimdall::GrammarDiagnostic>& grammar)
	{
		heimdall::LineTable lines;
		lines.Build(source);
		std::vector<SyntaxDiagnostic> out;
		out.reserve(grammar.size());
		for (const auto& diagnostic : grammar)
		{
			const auto position = lines.Lookup(diagnostic.offset);
			out.push_back({position.line, position.column, diagnostic.code, diagnostic.message,
					diagnostic.severity});
		}

		return out;
	}

	bool FormatSource(
		std::string_view source,
		const std::filesystem::path& path,
		const Options& options,
		const heimdall::ParseTree* tree,
		std::string& output,
		std::string& error)
	{
		heimdall::FormatOptions format_options = options.format_options;
		if (!options.rule_config_explicit)
		{
			// Per-file chain: <file dir> -> ... -> git root, so a config
			// inside the target subdirectory is honored even when the
			// command runs from elsewhere.
			auto found = heimdall::FindFormatOptions(path);
			if (!found)
			{
				error = found.error();
				return false;
			}

			if (*found)
			{
				format_options = * *found;
			}

			if (options.pointer_alignment_override)
			{
				format_options.pointer_alignment = options.pointer_alignment;
			}

			if (options.reference_alignment_override)
			{
				format_options.reference_alignment = options.reference_alignment;
			}
		}

		format_options.mainFileName = path.filename().string();
		output = tree != nullptr
		? heimdall::Formatter(format_options).Format(*tree)
		: heimdall::Formatter(format_options).Format(source);
		return true;
	}

	void ProcessFile(
		const std::filesystem::path& path,
		const Options& options,
		const heimdall::CompileDatabase* database,
		FileResult& result)
	{
		HEIMDALL_TRACE_SCOPE_DETAIL(Cli, "ProcessFile", path.generic_string());
		result.path = path;
		auto buffer = [&]
		{
			HEIMDALL_TRACE_SCOPE(Cli, "MappedBuffer::Open");
			return heimdall::MappedBuffer::Open(path.string());
		}
		();
		if (!buffer)
		{
			result.error = buffer.error();
			return;
		}

		const std::string_view source = buffer->view();
		// One parse per file shared by syntax diagnostics, the rule engine and
		// the semantic pass (was: each stage re-lexed the buffer from scratch).
		std::optional<heimdall::ParseTree> tree;
		heimdall::ParserOptions parser_options;
		if (options.command == Command::Parse || options.command == Command::Lint ||
			options.command == Command::Check)
		{
			parser_options = ParserOptionsForFile(path, options, database, source);
			{
				HEIMDALL_TRACE_SCOPE(Parse, "ParseTree::Parse");
				tree = heimdall::ParseTree::Parse(source, parser_options);
			}

			result.standard_name      = std::string(StandardName(tree->Standard()));
			result.syntax_diagnostics = ToSyntaxDiagnostics(source, tree->Diagnostics());
			if (options.command == Command::Parse)
			{
				const auto& soa = tree->NodesSoA();
				result.nodes.reserve(soa.size());
				for (std::size_t index = 0; index < soa.size(); ++index)
				{
					const std::size_t firstToken = soa.FirstToken(index);
					const std::size_t tokenCount = soa.TokenCount(index);
					std::size_t offset           = source.size();
					std::size_t length           = 0;
					if (firstToken < tree->Tokens().size() && tokenCount > 0)
					{
						const std::size_t last_index =
							std::min<std::size_t>(firstToken + tokenCount, tree->Tokens().size()) -
							1;
						offset                 = tree->Tokens()[firstToken].offset;
						const auto& last_token = tree->Tokens()[last_index];
						length                 = last_token.offset + last_token.length - offset;
					}

					result.nodes.push_back(
						{std::string(GrammarKindName(soa.Kind(index))), soa.Parent(index), offset, length});
				}

				return;
			}
		}

		if (options.semantic && database != nullptr)
		{
			const auto* command = database->Find(path);
			if (command != nullptr)
			{
				result.has_semantic_context = true;
				const heimdall::SemanticAnalyzer analyzer;
				const auto types  = analyzer.CollectTypeNames(source, command);
				result.type_count = types.size();
				result.semantic_diagnostics = tree ? analyzer.AnalyzeGccUnusedVariableWarnings(
					*tree, command, parser_options)
				: analyzer.AnalyzeUnusedLocals(source, command);
				std::unordered_set<std::string> no_values;
				std::size_t line_start = 0;
				while (line_start < source.size())
				{
					std::size_t line_end = source.find('\n', line_start);
					if (line_end == std::string_view::npos)
					{
						line_end = source.size();
					}

					const auto line = source.substr(line_start, line_end - line_start);
					switch (analyzer.ClassifyAsteriskStatement(line, types, no_values))
					{
					case heimdall::AsteriskMeaning::Declaration:
						++result.declaration_count;
						break;
					case heimdall::AsteriskMeaning::Multiplication:
						break;
					case heimdall::AsteriskMeaning::Ambiguous:
						++result.ambiguous_count;
						break;
					case heimdall::AsteriskMeaning::NotApplicable:
						break;
					}

					line_start = line_end == source.size() ? source.size() : line_end + 1;
				}
			}
		}

		if (options.command == Command::Format)
		{
			if (!FormatSource(
				source, path, options, tree ? & *tree : nullptr, result.output, result.error))
			{
				return;
			}

			result.changed = result.output != source;
		}
		else
		{
			heimdall::RuleOptions rule_options = options.rule_options;
			if (!options.rule_config_explicit &&
				(options.command == Command::Lint || options.command == Command::Check))
			{
				auto found = heimdall::FindRuleOptions(path);
				if (!found)
				{
					result.error = found.error();
					return;
				}

				if (*found)
				{
					rule_options = std::move(* *found);
				}

				rule_options.overrides.insert(
					rule_options.overrides.end(), options.rule_overrides.begin(),
					options.rule_overrides.end());
			}

			rule_options.main_file_name = path.filename().string();
			if (tree)
			{
				result.module       = heimdall::ExtractModuleUnit(*tree);
				result.rule_options = rule_options;
			}

			const heimdall::RuleEngine rule_engine(rule_options);
			if (!(tree && options.semantic && database != nullptr))
			{
				HEIMDALL_TRACE_SCOPE(Cli, "RuleEngine::Analyze");
				result.diagnostics =
					tree ? rule_engine.Analyze(*tree) : rule_engine.Analyze(source);
			}

			if (tree && options.semantic && database != nullptr)
			{
				// cpp/no-unused-include needs the headers on disk, so like the
				// other semantic rules it needs a compile command. Headers are
				// absent from compile databases: borrow the nearest entry, as the
				// language server does.
				std::vector<heimdall::Diagnostic> semantic;
				std::shared_ptr<const heimdall::IncludeProfile> profile;
				const auto* command = database->FindOrNearest(path);
				if (command != nullptr)
				{
					HEIMDALL_TRACE_SCOPE(Include, "IncludeAnalyzer");
					profile  = heimdall::IncludeAnalyzer::BuildProfile(path, *tree, command);
					semantic = heimdall::IncludeAnalyzer::Analyze(*tree, *profile);
				}

				// Rules on the bound semantic model need no compile command; the
				// project-level ones (include-what-you-use, modernize-final) see the
				// included headers only when there is a profile.
				const heimdall::ProjectContext context
				{
					path, profile.get(), command
				};
				// Batch analysis borrows the mapped buffer and tree for this
				// scope only; it does not allocate a project Workspace or copy
				// the source just to use the same analysis entry point as LSP.
				const auto borrowed = std::shared_ptr<const heimdall::ParseTree>(
					& *tree,
					[](const heimdall::ParseTree*) {});
				const heimdall::AnalysisContext analysis(
					heimdall::AnalysisSnapshot::FromSyntax(
					borrowed,
					parser_options,
					path),
					0);
				HEIMDALL_TRACE_SCOPE(Semantic, "AnalysisFeatures::Diagnostics");
				result.diagnostics =
					heimdall::AnalysisFeatures::Diagnostics(analysis, rule_engine, true, context);
				semantic = rule_engine.ApplyPolicy(std::move(semantic), *tree);
				std::erase_if(semantic,[&](const heimdall::Diagnostic& diagnostic)
					{
						const auto* info = heimdall::FindRuleByCode(diagnostic.code);
						return !rule_engine.Enabled(
						diagnostic.code, info ? info->default_enabled : false);
					});
				result.diagnostics.insert(
					result.diagnostics.end(), std::make_move_iterator(semantic.begin()),
					std::make_move_iterator(semantic.end()));
				std::stable_sort(result.diagnostics.begin(), result.diagnostics.end(),
					[](const heimdall::Diagnostic& a, const heimdall::Diagnostic& b)
					{
						return a.offset < b.offset;
					});
			}

			if (options.fix && !result.diagnostics.empty())
			{
				result.output = heimdall::RuleEngine::ApplyFixes(
					source, result.diagnostics, options.fix_unsafe);
				result.changed = result.output != source;
			}
		}
	}

	void RunParallel(
		const std::vector<std::filesystem::path>& files,
		const Options& options,
		const heimdall::CompileDatabase* database,
		std::vector<FileResult>& results)
	{
		results.resize(files.size());
		std::atomic_size_t next {0};
		const std::size_t count = std::min(options.jobs, files.size());
		std::vector<std::jthread> workers;
		workers.reserve(count);
		for (std::size_t i = 0; i < count; ++i)
		{
			workers.emplace_back([&]()
				{
					HEIMDALL_TRACE_THREAD("cli-worker");
					while (true)
					{
						const std::size_t index = next.fetch_add(1, std::memory_order_relaxed);
						if (index >= files.size())
						{
							break;
						}

						ProcessFile(files[index], options, database, results[index]);
					}
				});
		}

		workers.clear();
	}

} // namespace heimdall::cli
