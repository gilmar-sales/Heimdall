#include <Heimdall/SemanticAnalyzer.hpp>

#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

#include <Heimdall/FlowModel.hpp>
#include <Heimdall/Lexer.hpp>
#include <Heimdall/LineTable.hpp>
#include <Heimdall/Preprocessor.hpp>
#include <Heimdall/SemanticModel.hpp>
#include <Heimdall/TypeModel.hpp>

namespace heimdall
{

	namespace
	{

		bool IsWord(std::string_view value)
		{
			if (value.empty())
			{
				return false;
			}

			const char first = value.front();
			return (first >= 'a' && first <= 'z') ||(first >= 'A' && first <= 'Z') || first == '_';
		}

		struct IntegerTypeInfo
		{
			bool isUnsigned;
			std::uint8_t rank;
			std::string_view name;
		};

		std::optional<IntegerTypeInfo> IntegerType(const TypeTable& types, TypeId type)
		{
			const auto stripped = types.Strip(type);
			if (types.Kind(stripped) != TypeKind::Builtin)
			{
				return std::nullopt;
			}

			switch (static_cast<BuiltinType>(types.Arg(stripped)))
			{
			case BuiltinType::Char:
			case BuiltinType::SChar:
				return IntegerTypeInfo {false, 3, "int"};
			case BuiltinType::UChar:
				return IntegerTypeInfo {false, 3, "int"};
			case BuiltinType::Short:
			case BuiltinType::UShort:
				return IntegerTypeInfo {false, 3, "int"};
			case BuiltinType::Int:
				return IntegerTypeInfo {false, 3, "int"};
			case BuiltinType::UInt:
				return IntegerTypeInfo {true, 3, "unsigned int"};
			case BuiltinType::Long:
				return IntegerTypeInfo {false, 4, "long int"};
			case BuiltinType::ULong:
				return IntegerTypeInfo {true, 4, "long unsigned int"};
			case BuiltinType::LongLong:
				return IntegerTypeInfo {false, 5, "long long int"};
			case BuiltinType::ULongLong:
				return IntegerTypeInfo {true, 5, "long long unsigned int"};
			default:
				return std::nullopt;
			}
		}

		bool IsIntegerComparison(std::string_view spelling) noexcept
		{
			return spelling == "<" || spelling == ">" || spelling == "<=" ||
				spelling == ">=" || spelling == "==" || spelling == "!=";
		}

		std::optional<std::uint32_t> BinaryOperatorToken(
			const ParseTree& tree,
			const GrammarNodeSoA& nodes,
			std::uint32_t left,
			std::uint32_t right)
		{
			const auto& tokens = tree.Tokens();
			const auto begin = static_cast<std::size_t>(nodes.FirstToken(left)) +
				nodes.TokenCount(left);
			const auto end = nodes.FirstToken(right);
			for (std::size_t token = begin; token < end && token < tokens.size(); ++token)
			{
				if (tokens[token].kind != TokenKind::Whitespace &&
					tokens[token].kind != TokenKind::LineComment &&
					tokens[token].kind != TokenKind::BlockComment)
				{
					return static_cast<std::uint32_t>(token);
				}
			}

			return std::nullopt;
		}

		std::optional<std::int64_t> IntegerLiteralValue(std::string_view spelling) noexcept
		{
			while (!spelling.empty() &&
				(spelling.back() == 'u' || spelling.back() == 'U' ||
				spelling.back() == 'l' || spelling.back() == 'L'))
			{
				spelling.remove_suffix(1);
			}

			int base = 10;
			if (spelling.size() > 2 && spelling[0] == '0' &&
				(spelling[1] == 'x' || spelling[1] == 'X'))
			{
				spelling.remove_prefix(2);
				base = 16;
			}
			else if (spelling.size() > 1 && spelling[0] == '0')
			{
				spelling.remove_prefix(1);
				base = 8;
			}

			if (spelling.empty())
			{
				return std::int64_t {0};
			}

			std::uint64_t value = 0;
			const auto result = std::from_chars(spelling.data(), spelling.data() + spelling.size(), value,
				base);
			if (result.ec != std::errc {} || result.ptr != spelling.data() + spelling.size() ||
				value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
			{
				return std::nullopt;
			}

			return static_cast<std::int64_t>(value);
		}

		std::vector<std::string_view> SignificantTokens(std::string_view source)
		{
			std::vector<std::string_view> result;
			for (const auto& token : Lexer(source).Lex())
			{
				if (token.kind != TokenKind::Whitespace && token.kind != TokenKind::LineComment &&
					token.kind != TokenKind::BlockComment)
				{
					result.push_back(source.substr(token.offset, token.length));
				}
			}

			return result;
		}

		struct SignificantToken
		{
			std::string_view text;
			TokenKind kind;
			std::size_t offset;
		};

		// Non-owning preprocessor over the command's defines: avoids the deep copy
		// of the macro map per call. A filtered copy is built only when the command
		// carries -U undefines.
		Preprocessor MakePreprocessor(const CompileCommand* command)
		{
			static const Preprocessor::MacroMap kEmpty;
			if (command == nullptr)
			{
				return Preprocessor(kEmpty);
			}

			if (command->undefines.empty())
			{
				return Preprocessor(command->defines);
			}

			Preprocessor::MacroMap filtered = command->defines;
			for (const auto& name : command->undefines)
			{
				filtered.erase(name);
			}

			return Preprocessor(
				std::make_shared<const Preprocessor::MacroMap>(std::move(filtered)));
		}

		std::vector<std::string_view> SignificantViews(
			std::string_view source,
			const std::vector<Token>& tokens)
		{
			std::vector<std::string_view> result;
			result.reserve(tokens.size());
			for (const auto& token : tokens)
			{
				if (token.kind != TokenKind::Whitespace && token.kind != TokenKind::LineComment &&
					token.kind != TokenKind::BlockComment)
				{
					result.push_back(source.substr(token.offset, token.length));
				}
			}

			return result;
		}

		bool IsModifier(std::string_view token)
		{
			return token == "const" || token == "volatile" || token == "static" ||
				token == "constexpr" || token == "register" || token == "thread_local";
		}

		bool IsControlKeyword(std::string_view token)
		{
			return token == "if" || token == "for" || token == "while" || token == "switch" ||
				token == "catch";
		}

		bool IsClassBody(const std::vector<SignificantToken>& tokens, std::size_t open_brace)
		{
			for (std::size_t i = open_brace; i > 0; --i)
			{
				const auto token = tokens[i - 1].text;
				if (token == ";" || token == "{" || token == "}")
				{
					break;
				}

				if (token == "class" || token == "struct" || token == "union")
				{
					return true;
				}
			}

			return false;
		}

		bool IsFunctionBody(const std::vector<SignificantToken>& tokens, std::size_t open_brace)
		{
			if (open_brace == 0 || tokens[open_brace - 1].text != ")")
			{
				return false;
			}

			std::size_t depth = 0;
			for (std::size_t i = open_brace; i > 0; --i)
			{
				const auto token = tokens[i - 1].text;
				if (token == ")")
				{
					++depth;
				}
				else if (token == "(" && --depth == 0)
				{
					return i >= 2 && !IsControlKeyword(tokens[i - 2].text);
				}
			}

			return false;
		}

	} // namespace

	std::unordered_set<std::string> SemanticAnalyzer::CollectTypeNames(
		std::string_view source,
		const CompileCommand* command) const
	{
		return CollectTypeNamesFromViews(SignificantViews(source, Lexer(source).Lex()), command);
	}

	std::unordered_set<std::string> SemanticAnalyzer::CollectTypeNamesFromViews(
		const std::vector<std::string_view>& tokens,
		const CompileCommand* command) const
	{
		std::unordered_set<std::string> types = {
			"void", "bool", "char", "wchar_t", "char8_t", "char16_t",
			"char32_t", "short", "int", "long", "signed", "unsigned",
			"float", "double", "auto", "size_t", "std::size_t"
		};
		for (std::size_t i = 0; i + 1 < tokens.size(); ++i)
		{
			if (tokens[i] == "enum" && i + 2 < tokens.size() &&
				(tokens[i + 1] == "class" || tokens[i + 1] == "struct") && IsWord(tokens[i + 2]))
			{
				types.emplace(tokens[i + 2]);
			}
			else if ((tokens[i] == "class" || tokens[i] == "struct" || tokens[i] == "union" ||
				tokens[i] == "enum") &&
				IsWord(tokens[i + 1]))
			{
				types.emplace(tokens[i + 1]);
			}
			else if (tokens[i] == "using" && IsWord(tokens[i + 1]))
			{
				types.emplace(tokens[i + 1]);
			}
		}

		if (command != nullptr)
		{
			for (const auto& [name, value] : command->defines)
			{
				if (types.contains(value))
				{
					types.insert(name);
				}
			}

		}

		return types;
	}

	AsteriskMeaning SemanticAnalyzer::ClassifyAsteriskStatement(
		std::string_view statement,
		const std::unordered_set<std::string>& known_types,
		const std::unordered_set<std::string>& known_values) const
	{
		const auto tokens = SignificantTokens(statement);
		if (tokens.size() != 4 ||!IsWord(tokens[0]) || tokens[1] != "*" ||!IsWord(tokens[2]) ||
			tokens[3] != ";")
		{
			return AsteriskMeaning::NotApplicable;
		}

		if (known_types.contains(std::string(tokens[0])))
		{
			return AsteriskMeaning::Declaration;
		}

		if (known_values.contains(std::string(tokens[0])))
		{
			return AsteriskMeaning::Multiplication;
		}

		return AsteriskMeaning::Ambiguous;
	}

	std::vector<SemanticDiagnostic> SemanticAnalyzer::AnalyzeUnusedLocals(
		std::string_view source,
		const CompileCommand* command) const
	{
		const auto preprocessing = MakePreprocessor(command).Process(source);
		return AnalyzeUnusedLocalsImpl(source, Lexer(source).Lex(), preprocessing, command);
	}

	std::vector<SemanticDiagnostic> SemanticAnalyzer::AnalyzeUnusedLocals(
		const ParseTree& tree,
		const CompileCommand* command) const
	{
		// Only the active-range mask is recomputed (a cheap line scan); the
		// tokens themselves are reused from the tree (saves 2 full lexes).
		const auto preprocessing = MakePreprocessor(command).Process(tree.Source());
		return AnalyzeUnusedLocalsImpl(tree.Source(), tree.Tokens(), preprocessing, command);
	}

	std::vector<SemanticDiagnostic> SemanticAnalyzer::AnalyzeGccUnusedVariableWarnings(
		const ParseTree& tree,
		const CompileCommand* command,
		const ParserOptions& options) const
	{
		return AnalyzeGccUnusedVariableWarnings(tree, command, options, nullptr, nullptr);
	}

	std::vector<SemanticDiagnostic> SemanticAnalyzer::AnalyzeGccUnusedVariableWarnings(
		const ParseTree& tree,
		const CompileCommand* command,
		const ParserOptions& options,
		const SemanticModel* prebuiltModel,
		const TypeModel* prebuiltTypes) const
	{
		if (!options.gccWarningContext ||
			(!options.warnUnusedVariable && !options.warnUnusedParameter &&
			!options.warnUnusedFunction && !options.warnUnusedLabel &&
			!options.warnUnusedLocalTypedefs &&
			!options.warnUnusedValue &&
			!options.warnUninitialized &&
			!options.warnCharSubscripts &&
			!options.warnSignCompare &&
			!options.warnIntInBoolContext &&
			!options.warnBoolCompare &&
			!options.warnEnumCompare &&
			!options.warnTautologicalCompare &&
			!options.warnTypeLimits &&
			!options.warnFloatEqual &&
			!options.warnInitSelf &&
			options.warnUnusedButSetVariableLevel == 0 &&
			options.warnUnusedButSetParameterLevel == 0))
		{
			return {};
		}

		auto diagnostics = options.warnUnusedVariable
		? AnalyzeUnusedLocals(tree, command)
		: std::vector<SemanticDiagnostic> {};
		const auto option = options.errorUnusedVariable ? "-Werror=unused-variable"
		: "-Wunused-variable";
		for (auto& diagnostic : diagnostics)
		{
			const auto nameBegin = diagnostic.message.find('\'');
			const auto nameEnd = nameBegin == std::string::npos ? std::string::npos
			: diagnostic.message.find('\'', nameBegin + 1);
			if (nameBegin != std::string::npos && nameEnd != std::string::npos)
			{
				diagnostic.message = "unused variable " + diagnostic.message.substr(
					nameBegin, nameEnd - nameBegin + 1) + " [" + option + "]";
			}

			diagnostic.severity = options.errorUnusedVariable
			? GrammarDiagnosticSeverity::Error
			: GrammarDiagnosticSeverity::Warning;
		}

		const auto& nodes = tree.NodesSoA();
		LineTable line_table;
		line_table.Build(tree.Source());
		std::optional<SemanticModel> ownedModel;
		std::optional<TypeModel> ownedTypes;
		const auto getModel = [&]()->const SemanticModel &
		{
			if (prebuiltModel != nullptr)
			{
				return *prebuiltModel;
			}

			if (!ownedModel)
			{
				ownedModel.emplace(Binder::Bind(tree));
			}

			return *ownedModel;
		};
		const auto getTypes = [&]()->const TypeModel &
		{
			if (prebuiltTypes != nullptr)
			{
				return *prebuiltTypes;
			}

			if (!ownedTypes)
			{
				ownedTypes.emplace(Typer::Type(getModel()));
			}

			return *ownedTypes;
		};
		if (options.warnCharSubscripts || options.warnSignCompare ||
			options.warnIntInBoolContext || options.warnBoolCompare || options.warnEnumCompare ||
			options.warnTautologicalCompare || options.warnTypeLimits || options.warnFloatEqual)
		{
			const auto& model = getModel();
			const auto& types = getTypes();
			if (options.warnCharSubscripts)
			{
				for (std::size_t node = 0; node < nodes.size(); ++node)
				{
					if (nodes.Kind(node) != GrammarKind::SubscriptExpression)
					{
						continue;
					}

					const auto children = model.ChildrenOf(static_cast<std::uint32_t>(node));
					if (children.size() != 2)
					{
						continue;
					}

					const auto indexNode = children[1];
					if (!types.Types().IsBuiltin(types.NodeType(indexNode), BuiltinType::Char))
					{
						continue;
					}

					const auto tokenIndex = nodes.FirstToken(indexNode);
					if (tokenIndex >= tree.Tokens().size())
					{
						continue;
					}

					const auto& token   = tree.Tokens()[tokenIndex];
					const auto position = line_table.Lookup(token.offset);
					const bool isError  = options.errorCharSubscripts;
					const auto warningOption = isError
					? "-Werror=char-subscripts" : "-Wchar-subscripts";
					diagnostics.push_back({"semantic/char-subscript",
							"array subscript has type 'char' [" + std::string(warningOption) + "]",
							token.offset, token.length, position.line, position.column,
							isError ? GrammarDiagnosticSeverity::Error
							: GrammarDiagnosticSeverity::Warning});
				}
			}

			if (options.warnSignCompare)
			{
				const auto& tokenList = tree.Tokens();
				for (std::size_t node = 0; node < nodes.size(); ++node)
				{
					if (nodes.Kind(node) != GrammarKind::BinaryExpression)
					{
						continue;
					}

					const auto children = model.ChildrenOf(static_cast<std::uint32_t>(node));
					if (children.size() != 2)
					{
						continue;
					}

					const auto& typeTable = types.Types();
					const auto leftType   = IntegerType(typeTable, types.NodeType(children[0]));
					const auto rightType  = IntegerType(typeTable, types.NodeType(children[1]));
					if (!leftType ||!rightType || leftType->isUnsigned == rightType->isUnsigned)
					{
						continue;
					}

					const auto operatorBegin = static_cast<std::size_t>(nodes.FirstToken(children[0])) +
						nodes.TokenCount(children[0]);
					const auto operatorEnd    = nodes.FirstToken(children[1]);
					std::size_t operatorToken = tokenList.size();
					std::string_view operatorSpelling;
					for (std::size_t token = operatorBegin; token < operatorEnd && token < tokenList.size();
						++token)
					{
						if (tokenList[token].kind == TokenKind::Whitespace ||
							tokenList[token].kind == TokenKind::LineComment ||
							tokenList[token].kind == TokenKind::BlockComment)
						{
							continue;
						}

						operatorToken    = token;
						operatorSpelling = tree.Text(tokenList[token]);
						break;
					}

					if (operatorToken == tokenList.size() ||!IsIntegerComparison(operatorSpelling))
					{
						continue;
					}

					const auto isZeroLiteral = [&](std::uint32_t expression)
					{
						if (nodes.Kind(expression) != GrammarKind::LiteralExpression)
						{
							return false;
						}

						const auto index = nodes.FirstToken(expression);
						return index < tokenList.size() && tokenList[index].kind == TokenKind::Number &&
							IntegerLiteralValue(tree.Text(tokenList[index])) == 0;
					};
					if ((leftType->isUnsigned && isZeroLiteral(children[1])) ||
						(rightType->isUnsigned && isZeroLiteral(children[0])))
					{
						continue;
					}

					const auto& signedType   = leftType->isUnsigned ? *rightType : *leftType;
					const auto& unsignedType = leftType->isUnsigned ? *leftType : *rightType;
					if (signedType.rank > unsignedType.rank)
					{
						continue;
					}

					const auto tokenIndex = nodes.FirstToken(children[0]);
					if (tokenIndex >= tokenList.size())
					{
						continue;
					}

					const auto& token        = tokenList[tokenIndex];
					const auto position      = line_table.Lookup(token.offset);
					const bool isError       = options.errorSignCompare;
					const auto warningOption = isError ? "-Werror=sign-compare" : "-Wsign-compare";
					diagnostics.push_back({"semantic/sign-compare",
							"comparison of integer expressions of different signedness: '" +
							std::string(signedType.name) + "' and '" +
							std::string(unsignedType.name) + "' [" + warningOption + "]",
							token.offset, token.length, position.line, position.column,
							isError ? GrammarDiagnosticSeverity::Error
							: GrammarDiagnosticSeverity::Warning});
				}
			}

			if (options.warnIntInBoolContext)
			{
				const auto isBooleanContext = [&](std::uint32_t expression)
				{
					auto parent = nodes.Parent(expression);
					while (parent < nodes.size() &&
						(nodes.Kind(parent) == GrammarKind::ParenthesizedExpression ||
						nodes.Kind(parent) == GrammarKind::CastExpression))
					{
						expression = parent;
						parent     = nodes.Parent(parent);
					}

					if (parent >= nodes.size())
					{
						return false;
					}

					if (nodes.Kind(parent) == GrammarKind::BinaryExpression)
					{
						const auto children = model.ChildrenOf(parent);
						if (children.size() == 2 &&
							(children[0] == expression || children[1] == expression))
						{
							const auto operatorToken = BinaryOperatorToken(
								tree, nodes, children[0], children[1]);
							if (operatorToken)
							{
								const auto spelling = tree.Text(tree.Tokens()[*operatorToken]);
								return spelling == "&&" || spelling == "||";
							}
						}

						return false;
					}

					if (nodes.Kind(parent) == GrammarKind::ConditionalExpression)
					{
						const auto children = model.ChildrenOf(parent);
						return !children.empty() && children.front() == expression;
					}

					const auto parentKind = nodes.Kind(parent);
					if (parentKind != GrammarKind::IfStatement &&
						parentKind != GrammarKind::LoopStatement)
					{
						return false;
					}

					const auto& tokens    = tree.Tokens();
					const auto firstToken = static_cast<std::size_t>(nodes.FirstToken(parent));
					const auto nodeEnd    = std::min(tokens.size(), firstToken + nodes.TokenCount(parent));
					auto opening          = firstToken;
					while (opening < nodeEnd && tree.Text(tokens[opening]) != "(")
					{
						++opening;
					}

					if (opening == nodeEnd)
					{
						return false;
					}

					std::size_t closing         = opening + 1;
					std::size_t depth           = 1;
					std::size_t firstSemicolon  = nodeEnd;
					std::size_t secondSemicolon = nodeEnd;
					for (; closing < nodeEnd && depth != 0; ++closing)
					{
						const auto spelling = tree.Text(tokens[closing]);
						if (tokens[closing].kind == TokenKind::Whitespace ||
							tokens[closing].kind == TokenKind::LineComment ||
							tokens[closing].kind == TokenKind::BlockComment)
						{
							continue;
						}

						if (spelling == "(" || spelling == "[" || spelling == "{")
						{
							++depth;
						}
						else if (spelling == ")")
						{
							--depth;
						}
						else if ((spelling == "]" || spelling == "}") && depth > 1)
						{
							--depth;
						}
						else if (spelling == ";" && depth == 1)
						{
							if (firstSemicolon == nodeEnd)
							{
								firstSemicolon = closing;
							}
							else
							{
								secondSemicolon = closing;
							}
						}
					}

					const auto conditionBegin = parentKind == GrammarKind::LoopStatement &&
						secondSemicolon != nodeEnd ? firstSemicolon + 1
					: firstSemicolon != nodeEnd ? firstSemicolon + 1 : opening + 1;
					const auto conditionEnd = parentKind == GrammarKind::LoopStatement &&
						secondSemicolon != nodeEnd ? secondSemicolon
					: closing == 0 ? nodeEnd : closing - 1;
					const auto expressionBegin = nodes.FirstToken(expression);
					const auto expressionEnd = static_cast<std::size_t>(expressionBegin) +
						nodes.TokenCount(expression);
					return expressionBegin >= conditionBegin && expressionEnd <= conditionEnd;
				};

				for (std::size_t node = 0; node < nodes.size(); ++node)
				{
					if (nodes.Kind(node) != GrammarKind::BinaryExpression)
					{
						continue;
					}

					const auto children = model.ChildrenOf(static_cast<std::uint32_t>(node));
					if (children.size() != 2)
					{
						continue;
					}

					const auto operatorToken = BinaryOperatorToken(
						tree, nodes, children[0], children[1]);
					if (!operatorToken)
					{
						continue;
					}

					const auto& operatorSource  = tree.Tokens()[*operatorToken];
					const auto operatorSpelling = tree.Text(operatorSource);
					if ((operatorSpelling != "*" && operatorSpelling != "<<") ||
						!isBooleanContext(static_cast<std::uint32_t>(node)))
					{
						continue;
					}

					if (operatorSpelling == "<<")
					{
						const auto leftType = IntegerType(types.Types(), types.NodeType(children[0]));
						if (!leftType || leftType->isUnsigned)
						{
							continue;
						}
					}

					const auto position = line_table.Lookup(operatorSource.offset);
					const bool isError  = options.errorIntInBoolContext;
					const auto warningOption = isError
					? "-Werror=int-in-bool-context" : "-Wint-in-bool-context";
					const auto message = operatorSpelling == "*"
					? "'*' in boolean context, suggest '&&' instead ["
					: "'<<' in boolean context, did you mean '<'? [";
					diagnostics.push_back({"semantic/int-in-bool-context",
							std::string(message) + warningOption + "]",
							operatorSource.offset, operatorSource.length, position.line, position.column,
							isError ? GrammarDiagnosticSeverity::Error
							: GrammarDiagnosticSeverity::Warning});
				}
			}

			if (options.warnBoolCompare)
			{
				const auto integerConstant = [&](auto&& self,
					std::uint32_t expression)->std::optional<std::int64_t>
				{
					if (nodes.Kind(expression) == GrammarKind::LiteralExpression)
					{
						const auto tokenIndex = nodes.FirstToken(expression);
						if (tokenIndex < tree.Tokens().size() &&
							tree.Tokens()[tokenIndex].kind == TokenKind::Number)
						{
							return IntegerLiteralValue(tree.Text(tree.Tokens()[tokenIndex]));
						}

						return std::nullopt;
					}

					if (nodes.Kind(expression) != GrammarKind::UnaryExpression)
					{
						return std::nullopt;
					}

					const auto children = model.ChildrenOf(expression);
					if (children.size() != 1)
					{
						return std::nullopt;
					}

					const auto tokenIndex = nodes.FirstToken(expression);
					if (tokenIndex >= tree.Tokens().size())
					{
						return std::nullopt;
					}

					const auto op = tree.Text(tree.Tokens()[tokenIndex]);
					auto value    = self(self, children.front());
					if (!value)
					{
						return std::nullopt;
					}

					if (op == "-" && *value != std::numeric_limits<std::int64_t>::min())
					{
						return - *value;
					}

					return op == "+" ? value : std::nullopt;
				};

				const auto evaluate = [](std::string_view op, std::int64_t left,
					std::int64_t right)
				{
					if (op == "==")
					{
						return left == right;
					}

					if (op == "!=")
					{
						return left != right;
					}

					if (op == "<")
					{
						return left < right;
					}

					if (op == ">")
					{
						return left > right;
					}

					if (op == "<=")
					{
						return left <= right;
					}

					return left >= right;
				};

				for (std::size_t node = 0; node < nodes.size(); ++node)
				{
					if (nodes.Kind(node) != GrammarKind::BinaryExpression)
					{
						continue;
					}

					const auto children = model.ChildrenOf(static_cast<std::uint32_t>(node));
					if (children.size() != 2)
					{
						continue;
					}

					const bool leftBool  = types.Types().IsBool(types.NodeType(children[0]));
					const bool rightBool = types.Types().IsBool(types.NodeType(children[1]));
					if (leftBool == rightBool)
					{
						continue;
					}

					const auto opToken = BinaryOperatorToken(tree, nodes, children[0], children[1]);
					if (!opToken)
					{
						continue;
					}

					const auto& token = tree.Tokens()[*opToken];
					const auto op     = tree.Text(token);
					if (!IsIntegerComparison(op))
					{
						continue;
					}

					const auto constantNode = leftBool ? children[1] : children[0];
					const auto constant     = integerConstant(integerConstant, constantNode);
					if (!constant)
					{
						continue;
					}

					auto comparison = op;
					if (!leftBool)
					{
						if (comparison == "<")
						{
							comparison = ">";
						}
						else if (comparison == ">")
						{
							comparison = "<";
						}
						else if (comparison == "<=")
						{
							comparison = ">=";
						}
						else if (comparison == ">=")
						{
							comparison = "<=";
						}
					}

					const bool zeroResult = evaluate(comparison, 0, *constant);
					if (zeroResult != evaluate(comparison, 1, *constant))
					{
						continue;
					}

					const auto position      = line_table.Lookup(token.offset);
					const bool isError       = options.errorBoolCompare;
					const auto warningOption = isError ? "-Werror=bool-compare" : "-Wbool-compare";
					diagnostics.push_back({"semantic/bool-compare",
							"comparison of constant '" + std::to_string(*constant) +
							"' with boolean expression is always " +
							(zeroResult ? "true" : "false") + " [" + warningOption + "]",
							token.offset, token.length, position.line, position.column,
							isError ? GrammarDiagnosticSeverity::Error
							: GrammarDiagnosticSeverity::Warning});
				}
			}

			if (options.warnEnumCompare)
			{
				const auto& symbols = model.Symbols();
				for (std::size_t node = 0; node < nodes.size(); ++node)
				{
					if (nodes.Kind(node) != GrammarKind::BinaryExpression)
					{
						continue;
					}

					const auto children = model.ChildrenOf(static_cast<std::uint32_t>(node));
					if (children.size() != 2)
					{
						continue;
					}

					const auto leftType  = types.NodeType(children[0]);
					const auto rightType = types.NodeType(children[1]);
					if (types.Types().Kind(leftType) != TypeKind::Enum ||
						types.Types().Kind(rightType) != TypeKind::Enum ||
						types.Types().Arg(leftType) == types.Types().Arg(rightType))
					{
						continue;
					}

					const auto opToken = BinaryOperatorToken(tree, nodes, children[0], children[1]);
					if (!opToken ||!IsIntegerComparison(tree.Text(tree.Tokens()[*opToken])))
					{
						continue;
					}

					const auto leftSymbol  = types.Types().Arg(leftType);
					const auto rightSymbol = types.Types().Arg(rightType);
					if (leftSymbol >= symbols.Size() || rightSymbol >= symbols.Size() ||
						symbols.kind[leftSymbol] != SymbolKind::Enum ||
						symbols.kind[rightSymbol] != SymbolKind::Enum)
					{
						continue;
					}

					const auto& token        = tree.Tokens()[*opToken];
					const auto position      = line_table.Lookup(token.offset);
					const bool isError       = options.errorEnumCompare;
					const auto warningOption = isError ? "-Werror=enum-compare" : "-Wenum-compare";
					const auto leftName      = model.Names().Text(symbols.name[leftSymbol]);
					const auto rightName     = model.Names().Text(symbols.name[rightSymbol]);
					diagnostics.push_back({"semantic/enum-compare",
							"comparison between 'enum " + std::string(leftName) + "' and 'enum " +
							std::string(rightName) + "' [" + warningOption + "]",
							token.offset, token.length, position.line, position.column,
							isError ? GrammarDiagnosticSeverity::Error
							: GrammarDiagnosticSeverity::Warning});
				}
			}

			if (options.warnTautologicalCompare)
			{
				const auto& references = model.Refs();
				const auto integerConstant = [&](auto&& self,
					std::uint32_t expression)->std::optional<std::int64_t>
				{
					const auto kind = nodes.Kind(expression);
					if (kind == GrammarKind::LiteralExpression)
					{
						const auto token = nodes.FirstToken(expression);
						if (token < tree.Tokens().size() && tree.Tokens()[token].kind == TokenKind::Number)
						{
							return IntegerLiteralValue(tree.Text(tree.Tokens()[token]));
						}

						return std::nullopt;
					}

					if (kind != GrammarKind::UnaryExpression &&
						kind != GrammarKind::ParenthesizedExpression)
					{
						return std::nullopt;
					}

					const auto children = model.ChildrenOf(expression);
					if (children.size() != 1)
					{
						return std::nullopt;
					}

					auto value = self(self, children.front());
					if (!value || kind == GrammarKind::ParenthesizedExpression)
					{
						return value;
					}

					const auto token = nodes.FirstToken(expression);
					if (token >= tree.Tokens().size())
					{
						return std::nullopt;
					}

					const auto op = tree.Text(tree.Tokens()[token]);
					if (op == "-" && *value != std::numeric_limits<std::int64_t>::min())
					{
						return - *value;
					}

					return op == "+" ? value : std::nullopt;
				};

				for (std::size_t node = 0; node < nodes.size(); ++node)
				{
					if (nodes.Kind(node) != GrammarKind::BinaryExpression)
					{
						continue;
					}

					const auto comparisonChildren = model.ChildrenOf(static_cast<std::uint32_t>(node));
					if (comparisonChildren.size() != 2)
					{
						continue;
					}

					const auto comparisonToken = BinaryOperatorToken(
						tree, nodes, comparisonChildren[0], comparisonChildren[1]);
					if (!comparisonToken)
					{
						continue;
					}

					const auto comparison = tree.Text(tree.Tokens()[*comparisonToken]);
					if (comparison != "==" && comparison != "!=")
					{
						continue;
					}

					for (std::size_t side = 0; side < 2; ++side)
					{
						auto bitwiseNode        = comparisonChildren[side];
						const auto constantNode = comparisonChildren[1 - side];
						const auto constant     = integerConstant(integerConstant, constantNode);
						while (nodes.Kind(bitwiseNode) == GrammarKind::ParenthesizedExpression)
						{
							const auto wrapped = model.ChildrenOf(bitwiseNode);
							if (wrapped.size() != 1)
							{
								break;
							}

							bitwiseNode = wrapped.front();
						}

						if (!constant || nodes.Kind(bitwiseNode) != GrammarKind::BinaryExpression)
						{
							continue;
						}

						const auto bitwiseChildren = model.ChildrenOf(bitwiseNode);
						if (bitwiseChildren.size() != 2)
						{
							continue;
						}

						const auto bitwiseToken = BinaryOperatorToken(
							tree, nodes, bitwiseChildren[0], bitwiseChildren[1]);
						if (!bitwiseToken)
						{
							continue;
						}

						const auto bitwiseOp = tree.Text(tree.Tokens()[*bitwiseToken]);
						if (bitwiseOp != "&" && bitwiseOp != "|")
						{
							continue;
						}

						const auto maskLeft  = integerConstant(integerConstant, bitwiseChildren[0]);
						const auto maskRight = integerConstant(integerConstant, bitwiseChildren[1]);
						if (maskLeft.has_value() == maskRight.has_value())
						{
							continue;
						}

						const auto mask = maskLeft ? *maskLeft : *maskRight;
						const bool impossible = bitwiseOp == "&"
						? ((*constant & mask) != *constant)
						: ((*constant & mask) != mask);
						if (!impossible)
						{
							continue;
						}

						const bool alwaysTrue = comparison == "!=";
						const auto& token     = tree.Tokens()[*comparisonToken];
						const auto position   = line_table.Lookup(token.offset);
						const bool isError    = options.errorTautologicalCompare;
						const auto warningOption = isError
						? "-Werror=tautological-compare" : "-Wtautological-compare";
						diagnostics.push_back({"semantic/tautological-compare",
								std::string("bitwise comparison always evaluates to ") +
								(alwaysTrue ? "true" : "false") + " [" + warningOption + "]",
								token.offset, token.length, position.line, position.column,
								isError ? GrammarDiagnosticSeverity::Error
								: GrammarDiagnosticSeverity::Warning});
						break;
					}
				}

				for (std::size_t node = 0; node < nodes.size(); ++node)
				{
					if (nodes.Kind(node) != GrammarKind::BinaryExpression)
					{
						continue;
					}

					const auto children = model.ChildrenOf(static_cast<std::uint32_t>(node));
					if (children.size() != 2 ||
						nodes.Kind(children[0]) != GrammarKind::IdentifierExpression ||
						nodes.Kind(children[1]) != GrammarKind::IdentifierExpression)
					{
						continue;
					}

					const auto leftToken  = nodes.FirstToken(children[0]);
					const auto rightToken = nodes.FirstToken(children[1]);
					SymbolId leftSymbol   = kNone;
					SymbolId rightSymbol  = kNone;
					for (std::size_t reference = 0; reference < references.token.size(); ++reference)
					{
						if (references.token[reference] == leftToken)
						{
							leftSymbol = references.target[reference];
						}

						if (references.token[reference] == rightToken)
						{
							rightSymbol = references.target[reference];
						}
					}

					if (leftSymbol == kNone || leftSymbol != rightSymbol ||
						!IntegerType(types.Types(), types.NodeType(children[0])))
					{
						continue;
					}

					const auto opToken = BinaryOperatorToken(tree, nodes, children[0], children[1]);
					if (!opToken)
					{
						continue;
					}

					const auto op = tree.Text(tree.Tokens()[*opToken]);
					if (!IsIntegerComparison(op))
					{
						continue;
					}

					const bool alwaysTrue = op == "==" || op == "<=" || op == ">=";
					const auto& token     = tree.Tokens()[*opToken];
					const auto position   = line_table.Lookup(token.offset);
					const bool isError    = options.errorTautologicalCompare;
					const auto warningOption = isError
					? "-Werror=tautological-compare" : "-Wtautological-compare";
					diagnostics.push_back({"semantic/tautological-compare",
							std::string("self-comparison always evaluates to ") +
							(alwaysTrue ? "true" : "false") + " [" + warningOption + "]",
							token.offset, token.length, position.line, position.column,
							isError ? GrammarDiagnosticSeverity::Error
							: GrammarDiagnosticSeverity::Warning});
				}
			}

			if (options.warnFloatEqual)
			{
				for (std::size_t node = 0; node < nodes.size(); ++node)
				{
					if (nodes.Kind(node) != GrammarKind::BinaryExpression)
					{
						continue;
					}

					const auto children = model.ChildrenOf(static_cast<std::uint32_t>(node));
					if (children.size() != 2)
					{
						continue;
					}

					const auto opToken = BinaryOperatorToken(tree, nodes, children[0], children[1]);
					if (!opToken)
					{
						continue;
					}

					const auto op = tree.Text(tree.Tokens()[*opToken]);
					if (op != "==" && op != "!=")
					{
						continue;
					}

					const auto isFloating = [&](std::uint32_t expression)
					{
						const auto type = types.Types().Strip(types.NodeType(expression));
						if (types.Types().Kind(type) != TypeKind::Builtin)
						{
							return false;
						}

						const auto builtin = static_cast<BuiltinType>(types.Types().Arg(type));
						return builtin == BuiltinType::Float || builtin == BuiltinType::Double ||
							builtin == BuiltinType::LongDouble;
					};
					if (!isFloating(children[0]) && !isFloating(children[1]))
					{
						continue;
					}

					const auto& token        = tree.Tokens()[*opToken];
					const auto position      = line_table.Lookup(token.offset);
					const bool isError       = options.errorFloatEqual;
					const auto warningOption = isError ? "-Werror=float-equal" : "-Wfloat-equal";
					diagnostics.push_back({"semantic/float-equal",
							"comparing floating-point with '==' or '!=' is unsafe [" +
							std::string(warningOption) + "]",
							token.offset, token.length, position.line, position.column,
							isError ? GrammarDiagnosticSeverity::Error
							: GrammarDiagnosticSeverity::Warning});
				}
			}

			if (options.warnTypeLimits)
			{
				const auto& references = model.Refs();
				const auto integerConstant = [&](auto&& self,
					std::uint32_t expression)->std::optional<std::int64_t>
				{
					const auto kind = nodes.Kind(expression);
					if (kind == GrammarKind::LiteralExpression)
					{
						const auto index = nodes.FirstToken(expression);
						if (index < tree.Tokens().size() && tree.Tokens()[index].kind == TokenKind::Number)
						{
							return IntegerLiteralValue(tree.Text(tree.Tokens()[index]));
						}

						return std::nullopt;
					}

					if (kind != GrammarKind::UnaryExpression &&
						kind != GrammarKind::ParenthesizedExpression)
					{
						return std::nullopt;
					}

					const auto nested = model.ChildrenOf(expression);
					if (nested.size() != 1)
					{
						return std::nullopt;
					}

					auto value = self(self, nested.front());
					if (!value || kind == GrammarKind::ParenthesizedExpression)
					{
						return value;
					}

					const auto index = nodes.FirstToken(expression);
					if (index >= tree.Tokens().size())
					{
						return std::nullopt;
					}

					const auto op = tree.Text(tree.Tokens()[index]);
					if (op == "-" && *value != std::numeric_limits<std::int64_t>::min())
					{
						return - *value;
					}

					return op == "+" ? value : std::nullopt;
				};

				for (std::size_t node = 0; node < nodes.size(); ++node)
				{
					if (nodes.Kind(node) != GrammarKind::BinaryExpression)
					{
						continue;
					}

					const auto children = model.ChildrenOf(static_cast<std::uint32_t>(node));
					if (children.size() != 2)
					{
						continue;
					}

					const auto operatorToken = BinaryOperatorToken(
						tree, nodes, children[0], children[1]);
					if (!operatorToken)
					{
						continue;
					}

					auto comparison = tree.Text(tree.Tokens()[*operatorToken]);
					if (!IsIntegerComparison(comparison))
					{
						continue;
					}

					for (std::size_t side = 0; side < 2; ++side)
					{
						const auto variable = children[side];
						const auto constant = children[1 - side];
						if (nodes.Kind(variable) != GrammarKind::IdentifierExpression)
						{
							continue;
						}

						const auto constantValue = integerConstant(integerConstant, constant);
						if (!constantValue)
						{
							continue;
						}

						const auto variableToken = nodes.FirstToken(variable);
						SymbolId symbol          = kNone;
						for (std::size_t reference = 0; reference < references.token.size(); ++reference)
						{
							if (references.token[reference] == variableToken)
							{
								symbol = references.target[reference];
								break;
							}
						}

						if (symbol == kNone)
						{
							continue;
						}

						const auto type = types.Types().Strip(types.SymbolType(symbol));
						if (types.Types().Kind(type) != TypeKind::Builtin)
						{
							continue;
						}

						const auto builtin = static_cast<BuiltinType>(types.Types().Arg(type));

						if (side == 1)
						{
							if (comparison == "<")
							{
								comparison = ">";
							}
							else if (comparison == ">")
							{
								comparison = "<";
							}
							else if (comparison == "<=")
							{
								comparison = ">=";
							}
							else if (comparison == ">=")
							{
								comparison = "<=";
							}
						}

						std::optional<std::pair<std::int64_t, std::int64_t>> range;
						switch (builtin)
						{
						case BuiltinType::SChar:
							range = {
								{
									std::numeric_limits<signed char>::min(),
										std::numeric_limits<signed char>::max()
							}};
							break;
						case BuiltinType::UChar:
							range = {
								{
									0, std::numeric_limits<unsigned char>::max()
							}};
							break;
						case BuiltinType::Short:
							range = {
								{
									std::numeric_limits<short>::min(),
										std::numeric_limits<short>::max()
							}};
							break;
						case BuiltinType::UShort:
							range = {
								{
									0, std::numeric_limits<unsigned short>::max()
							}};
							break;
						case BuiltinType::Int:
							range = {
								{
									std::numeric_limits<int>::min(), std::numeric_limits<int>::max()
							}};
							break;
						case BuiltinType::Long:
							range = {
								{
									std::numeric_limits<long>::min(), std::numeric_limits<long>::max()
							}};
							break;
						case BuiltinType::LongLong:
							range = {
								{
									std::numeric_limits<long long>::min(),
										std::numeric_limits<long long>::max()
							}};
							break;
						default:
							break;
						}

						if (builtin == BuiltinType::Int || builtin == BuiltinType::Long ||
							builtin == BuiltinType::LongLong)
						{
							const auto constantType = types.Types().Strip(types.NodeType(constant));
							if (types.Types().Kind(constantType) != TypeKind::Builtin)
							{
								continue;
							}

							const auto constantBuiltin =
								static_cast<BuiltinType>(types.Types().Arg(constantType));
							const auto rank = [](BuiltinType value)
							{
								switch (value)
								{
								case BuiltinType::Char:
								case BuiltinType::SChar:
								case BuiltinType::UChar:
									return 1;
								case BuiltinType::Short:
								case BuiltinType::UShort:
									return 2;
								case BuiltinType::Int:
								case BuiltinType::UInt:
									return 3;
								case BuiltinType::Long:
								case BuiltinType::ULong:
									return 4;
								case BuiltinType::LongLong:
								case BuiltinType::ULongLong:
									return 5;
								default:
									return 0;
								}
							};
							if (rank(constantBuiltin) <= rank(builtin))
							{
								continue;
							}
						}

						std::optional<bool> constantResult;
						if (range)
						{
							const auto[minimum, maximum] = *range;
							if (comparison == "<" && maximum < * constantValue)
							{
								constantResult = true;
							}
							else if (comparison == "<" && minimum >= * constantValue)
							{
								constantResult = false;
							}
							else if (comparison == "<=" && maximum <= * constantValue)
							{
								constantResult = true;
							}
							else if (comparison == "<=" && minimum > * constantValue)
							{
								constantResult = false;
							}
							else if (comparison == ">" && minimum > * constantValue)
							{
								constantResult = true;
							}
							else if (comparison == ">" && maximum <= * constantValue)
							{
								constantResult = false;
							}
							else if (comparison == ">=" && minimum >= * constantValue)
							{
								constantResult = true;
							}
							else if (comparison == ">=" && maximum < * constantValue)
							{
								constantResult = false;
							}
							else if (comparison == "==" && (*constantValue < minimum ||
								*constantValue > maximum))
							{
								constantResult = false;
							}
							else if (comparison == "!=" && (*constantValue < minimum ||
								*constantValue > maximum))
							{
								constantResult = true;
							}
						}
						else if ((builtin == BuiltinType::UInt || builtin == BuiltinType::ULong ||
							builtin == BuiltinType::ULongLong || builtin == BuiltinType::SizeT) &&
							*constantValue == 0)
						{
							if (comparison == "<")
							{
								constantResult = false;
							}
							else if (comparison == ">=")
							{
								constantResult = true;
							}
						}

						if (!constantResult)
						{
							continue;
						}

						const bool alwaysTrue    = *constantResult;
						const auto& token        = tree.Tokens()[*operatorToken];
						const auto position      = line_table.Lookup(token.offset);
						const bool isError       = options.errorTypeLimits;
						const auto warningOption = isError ? "-Werror=type-limits" : "-Wtype-limits";
						const auto message = range
						? std::string("comparison is always ") +(alwaysTrue ? "true" : "false") +
							" due to limited range of data type [" + warningOption + "]"
						: "comparison of unsigned expression in '" + std::string(comparison) +
							"' is always " +(alwaysTrue ? "true" : "false") +
							" [" + warningOption + "]";
						diagnostics.push_back({"semantic/type-limits", message, token.offset,
								token.length, position.line, position.column,
								isError ? GrammarDiagnosticSeverity::Error
								: GrammarDiagnosticSeverity::Warning});
						break;
					}
				}
			}
		}

		if (options.warnUnusedFunction)
		{
			for (std::size_t function = 0; function < nodes.size(); ++function)
			{
				if (nodes.Kind(function) != GrammarKind::FunctionDefinition)
				{
					continue;
				}

				const auto first = nodes.FirstToken(function);
				const auto end = std::min<std::size_t>(tree.Tokens().size(),
					static_cast<std::size_t>(first) + nodes.TokenCount(function));
				bool isMemberFunction = false;
				for (std::size_t parent = nodes.Parent(function), steps = 0;
					parent < nodes.size() && steps < nodes.size();
					parent = nodes.Parent(parent), ++steps)
				{
					if (nodes.Kind(parent) == GrammarKind::RecordDefinition)
					{
						isMemberFunction = true;
						break;
					}
				}

				if (isMemberFunction)
				{
					continue;
				}

				std::size_t nameNode = function + 1;
				for (; nameNode < nodes.SubtreeEnd(function); ++nameNode)
				{
					if (nodes.Kind(nameNode) == GrammarKind::DeclaredName)
					{
						break;
					}
				}

				if (nameNode >= nodes.SubtreeEnd(function))
				{
					continue;
				}

				const auto nameToken = nodes.FirstToken(nameNode);
				if (nameToken >= end || nameToken >= tree.Tokens().size())
				{
					continue;
				}

				bool isStatic = false;
				bool isInline = false;
				for (std::size_t tokenIndex = first; tokenIndex < nameToken; ++tokenIndex)
				{
					const auto& token   = tree.Tokens()[tokenIndex];
					const auto spelling = tree.Source().substr(token.offset, token.length);
					isStatic            = isStatic || spelling == "static";
					isInline = isInline || spelling == "inline" || spelling == "constexpr" ||
						spelling == "consteval";
				}

				if (!isStatic || isInline)
				{
					continue;
				}

				const auto& name    = tree.Tokens()[nameToken];
				const auto nameText = tree.Source().substr(name.offset, name.length);
				bool used           = false;
				for (std::size_t tokenIndex = 0; tokenIndex < tree.Tokens().size(); ++tokenIndex)
				{
					const auto& candidate = tree.Tokens()[tokenIndex];
					if (tokenIndex != nameToken && candidate.kind == TokenKind::Identifier &&
						tree.Source().substr(candidate.offset, candidate.length) == nameText)
					{
						used = true;
						break;
					}
				}

				if (used)
				{
					continue;
				}

				auto signatureEnd = name.offset + name.length;
				for (std::size_t tokenIndex = nameToken + 1; tokenIndex < end; ++tokenIndex)
				{
					const auto& token = tree.Tokens()[tokenIndex];
					if (tree.Source().substr(token.offset, token.length) == "{")
					{
						signatureEnd = token.offset;
						break;
					}
				}

				auto signatureStart = tree.Tokens()[first].offset;
				auto signature = tree.Source().substr(
					signatureStart, signatureEnd - signatureStart);
				while (signature.starts_with("static"))
				{
					signature.remove_prefix(6);
					while (!signature.empty() && signature.front() == ' ')
					{
						signature.remove_prefix(1);
					}
				}

				while (!signature.empty() &&
					(signature.back() == ' ' || signature.back() == '\t' ||
					signature.back() == '\r' || signature.back() == '\n'))
				{
					signature.remove_suffix(1);
				}

				const auto position = line_table.Lookup(name.offset);
				const auto warningOption = options.errorUnusedFunction
				? "-Werror=unused-function" : "-Wunused-function";
				diagnostics.push_back({"semantic/no-unused-function",
						"'" + std::string(signature) + "' defined but not used [" + warningOption + "]",
						name.offset, name.length, position.line, position.column,
						options.errorUnusedFunction ? GrammarDiagnosticSeverity::Error
						: GrammarDiagnosticSeverity::Warning});
			}
		}

		if (options.warnUnusedLocalTypedefs)
		{
			for (std::size_t nameNode = 0; nameNode < nodes.size(); ++nameNode)
			{
				if (nodes.Kind(nameNode) != GrammarKind::DeclaredName)
				{
					continue;
				}

				const auto nameIndex = nodes.FirstToken(nameNode);
				if (nameIndex >= tree.Tokens().size() ||
					tree.Tokens()[nameIndex].kind != TokenKind::Identifier)
				{
					continue;
				}

				std::size_t declaration = nodes.size();
				std::size_t function    = nodes.size();
				for (std::size_t parent = nodes.Parent(nameNode), steps = 0;
					parent < nodes.size() && steps < nodes.size();
					++steps)
				{
					const auto kind = nodes.Kind(parent);
					if (kind == GrammarKind::DeclarationStatement)
					{
						declaration = parent;
					}

					if (kind == GrammarKind::FunctionDefinition ||
						kind == GrammarKind::LambdaExpression)
					{
						function = parent;
						break;
					}

					const auto next = nodes.Parent(parent);
					if (next == parent)
					{
						break;
					}

					parent = next;
				}

				if (declaration >= nodes.size() || function >= nodes.size())
				{
					continue;
				}

				const auto declarationFirst = nodes.FirstToken(declaration);
				const auto declarationEnd = std::min<std::size_t>(tree.Tokens().size(),
					static_cast<std::size_t>(declarationFirst) +
					nodes.TokenCount(declaration));
				bool isTypedef = false;
				for (std::size_t tokenIndex = declarationFirst; tokenIndex < nameIndex;
					++tokenIndex)
				{
					const auto& token = tree.Tokens()[tokenIndex];
					if (tree.Source().substr(token.offset, token.length) == "typedef")
					{
						isTypedef = true;
						break;
					}
				}

				if (!isTypedef || nameIndex >= declarationEnd)
				{
					continue;
				}

				const auto functionFirst = nodes.FirstToken(function);
				const auto functionEnd = std::min<std::size_t>(tree.Tokens().size(),
					static_cast<std::size_t>(functionFirst) + nodes.TokenCount(function));
				const auto& nameToken = tree.Tokens()[nameIndex];
				const auto name       = tree.Source().substr(nameToken.offset, nameToken.length);
				bool used             = false;
				for (std::size_t tokenIndex = declarationEnd; tokenIndex < functionEnd;
					++tokenIndex)
				{
					const auto& candidate = tree.Tokens()[tokenIndex];
					if (candidate.kind == TokenKind::Identifier &&
						tree.Source().substr(candidate.offset, candidate.length) == name)
					{
						used = true;
						break;
					}
				}

				if (used)
				{
					continue;
				}

				const auto position = line_table.Lookup(nameToken.offset);
				const auto warningOption = options.errorUnusedLocalTypedefs
				? "-Werror=unused-local-typedefs" : "-Wunused-local-typedefs";
				diagnostics.push_back({"semantic/no-unused-local-typedef",
						"typedef '" + std::string(name) + "' locally defined but not used [" +
						warningOption + "]",
						nameToken.offset, nameToken.length, position.line, position.column,
						options.errorUnusedLocalTypedefs ? GrammarDiagnosticSeverity::Error
						: GrammarDiagnosticSeverity::Warning});
			}
		}

		if (options.warnUnusedLabel)
		{
			const auto nextSignificant = [&](std::size_t tokenIndex)
			{
				while (tokenIndex < tree.Tokens().size())
				{
					const auto kind = tree.Tokens()[tokenIndex].kind;
					if (kind != TokenKind::Whitespace && kind != TokenKind::LineComment &&
						kind != TokenKind::BlockComment)
					{
						break;
					}

					++tokenIndex;
				}

				return tokenIndex;
			};

			for (std::size_t label = 0; label < nodes.size(); ++label)
			{
				if (nodes.Kind(label) != GrammarKind::LabelStatement)
				{
					continue;
				}

				const auto nameIndex = nodes.FirstToken(label);
				if (nameIndex >= tree.Tokens().size())
				{
					continue;
				}

				const auto& nameToken = tree.Tokens()[nameIndex];
				const auto name       = tree.Source().substr(nameToken.offset, nameToken.length);
				std::size_t function  = nodes.Parent(label);
				for (std::size_t steps = 0; function < nodes.size() && steps < nodes.size(); ++steps)
				{
					if (nodes.Kind(function) == GrammarKind::FunctionDefinition ||
						nodes.Kind(function) == GrammarKind::LambdaExpression)
					{
						break;
					}

					const auto parent = nodes.Parent(function);
					if (parent == function)
					{
						function = nodes.size();
						break;
					}

					function = parent;
				}

				if (function >= nodes.size())
				{
					continue;
				}

				const auto first = nodes.FirstToken(function);
				const auto end = std::min<std::size_t>(tree.Tokens().size(),
					static_cast<std::size_t>(first) + nodes.TokenCount(function));
				bool used = false;
				for (std::size_t tokenIndex = first; tokenIndex < end; ++tokenIndex)
				{
					const auto& token = tree.Tokens()[tokenIndex];
					if (tree.Source().substr(token.offset, token.length) != "goto")
					{
						continue;
					}

					const auto targetIndex = nextSignificant(tokenIndex + 1);
					if (targetIndex < end && tree.Tokens()[targetIndex].kind == TokenKind::Identifier &&
						tree.Source().substr(tree.Tokens()[targetIndex].offset,
						tree.Tokens()[targetIndex].length) == name)
					{
						used = true;
						break;
					}
				}

				if (used)
				{
					continue;
				}

				const auto position = line_table.Lookup(nameToken.offset);
				const auto warningOption = options.errorUnusedLabel
				? "-Werror=unused-label" : "-Wunused-label";
				diagnostics.push_back({"semantic/no-unused-label",
						"label '" + std::string(name) + "' defined but not used [" + warningOption + "]",
						nameToken.offset, nameToken.length, position.line, position.column,
						options.errorUnusedLabel ? GrammarDiagnosticSeverity::Error
						: GrammarDiagnosticSeverity::Warning});
			}
		}

		if (options.warnUnusedParameter)
		{
			for (std::size_t parameter = 0; parameter < nodes.size(); ++parameter)
			{
				if (nodes.Kind(parameter) != GrammarKind::ParameterDeclaration)
				{
					continue;
				}

				std::size_t function = nodes.Parent(parameter);
				for (std::size_t steps = 0; function < nodes.size() &&
					steps < nodes.size() &&
					nodes.Kind(function) != GrammarKind::FunctionDefinition; ++steps)
				{
					const auto parent = nodes.Parent(function);
					if (parent == function)
					{
						function = nodes.size();
						break;
					}

					function = parent;
				}

				if (function >= nodes.size())
				{
					continue;
				}

				for (std::size_t nameNode = parameter + 1;
					nameNode < nodes.SubtreeEnd(parameter); ++nameNode)
				{
					if (nodes.Kind(nameNode) != GrammarKind::DeclaredName)
					{
						continue;
					}

					const auto tokenIndex = nodes.FirstToken(nameNode);
					if (tokenIndex >= tree.Tokens().size())
					{
						continue;
					}

					const auto& token = tree.Tokens()[tokenIndex];
					const auto name   = tree.Source().substr(token.offset, token.length);
					bool used         = false;
					const auto first  = nodes.FirstToken(function);
					const auto end = std::min<std::size_t>(tree.Tokens().size(),
						static_cast<std::size_t>(first) + nodes.TokenCount(function));
					for (std::size_t i = first; i < end; ++i)
					{
						const auto& candidate = tree.Tokens()[i];
						if (candidate.kind == TokenKind::Identifier && candidate.offset != token.offset &&
							tree.Source().substr(candidate.offset, candidate.length) == name)
						{
							used = true;
							break;
						}
					}

					if (!used)
					{
						const auto position = line_table.Lookup(token.offset);
						const auto warningOption = options.errorUnusedParameter ? "-Werror=unused-parameter"
						: "-Wunused-parameter";
						diagnostics.push_back({"semantic/no-unused-parameter",
								"unused parameter '" + std::string(name) + "' [" + warningOption + "]",
								token.offset, token.length, position.line, position.column,
								options.errorUnusedParameter ? GrammarDiagnosticSeverity::Error
								: GrammarDiagnosticSeverity::Warning});
					}
				}
			}
		}

		if (options.warnUnusedButSetVariableLevel != 0 ||
			options.warnUnusedButSetParameterLevel != 0)
		{
			std::vector<std::size_t> significant;
			significant.reserve(tree.Tokens().size());
			for (std::size_t i = 0; i < tree.Tokens().size(); ++i)
			{
				const auto kind = tree.Tokens()[i].kind;
				if (kind != TokenKind::Whitespace && kind != TokenKind::LineComment &&
					kind != TokenKind::BlockComment)
				{
					significant.push_back(i);
				}
			}

			const auto assignmentOperator = [](std::string_view text)
			{
				return text == "=" || text == "+=" || text == "-=" || text == "*=" ||
					text == "/=" || text == "%=" || text == "&=" || text == "|=" ||
					text == "^=" || text == "<<=" || text == ">>=";
			};
			const auto operatorText = [&](std::size_t significantIndex)
			{
				if (significantIndex >= significant.size())
				{
					return std::string_view {};
				}

				const auto& token = tree.Tokens()[significant[significantIndex]];
				return tree.Source().substr(token.offset, token.length);
			};
			const auto hasReadAfterDeclaration = [&](std::uint32_t declarationToken,
				std::uint32_t endToken,
				std::string_view name,
				int level)
			{
				bool assigned = false;
				bool used     = false;
				const auto begin = std::lower_bound(
					significant.begin(), significant.end(),
					static_cast<std::size_t>(declarationToken) + 1);
				for (auto i = static_cast<std::size_t>(begin - significant.begin());
					i < significant.size() && significant[i] < endToken; ++i)
				{
					const auto& token = tree.Tokens()[significant[i]];
					if (token.kind != TokenKind::Identifier ||
						tree.Source().substr(token.offset, token.length) != name)
					{
						continue;
					}

					const auto previous = i == 0 ? std::string_view {}: operatorText(i - 1);
					const auto next     = operatorText(i + 1);
					if (assignmentOperator(next))
					{
						assigned = true;
						if (next != "=" && level < 3)
						{
							used = true;
						}
					}
					else if (previous == "++" || previous == "--" ||
						next == "++" || next == "--")
					{
						assigned = true;
						if (level < 2)
						{
							used = true;
						}
					}
					else
					{
						used = true;
					}
				}

				return assigned && !used;
			};

			for (std::size_t nameNode = 0; nameNode < nodes.size(); ++nameNode)
			{
				if (nodes.Kind(nameNode) != GrammarKind::DeclaredName)
				{
					continue;
				}

				const auto tokenIndex = nodes.FirstToken(nameNode);
				if (tokenIndex >= tree.Tokens().size() ||
					tree.Tokens()[tokenIndex].kind != TokenKind::Identifier)
				{
					continue;
				}

				bool isParameter     = false;
				bool isLocal         = false;
				std::size_t function = nodes.Parent(nameNode);
				for (std::size_t parent = function, steps = 0;
					parent < nodes.size() && steps < nodes.size(); ++steps)
				{
					const auto kind = nodes.Kind(parent);
					if (kind == GrammarKind::ParameterDeclaration)
					{
						isParameter = true;
						break;
					}

					if (kind == GrammarKind::DeclarationStatement)
					{
						isLocal = true;
						break;
					}

					if (kind == GrammarKind::FunctionDefinition || kind == GrammarKind::LambdaExpression)
					{
						break;
					}

					const auto next = nodes.Parent(parent);
					if (next == parent)
					{
						break;
					}

					parent = next;
				}

				if (!isParameter && !isLocal)
				{
					continue;
				}

				function = nodes.Parent(nameNode);
				for (std::size_t steps = 0; function < nodes.size() && steps < nodes.size() &&
					nodes.Kind(function) != GrammarKind::FunctionDefinition &&
					nodes.Kind(function) != GrammarKind::LambdaExpression; ++steps)
				{
					const auto parent = nodes.Parent(function);
					if (parent == function)
					{
						function = nodes.size();
						break;
					}

					function = parent;
				}

				if (function >= nodes.size() ||(isLocal && !options.warnUnusedButSetVariableLevel) ||
					(isParameter && !options.warnUnusedButSetParameterLevel))
				{
					continue;
				}

				const auto& token = tree.Tokens()[tokenIndex];
				const auto name   = tree.Source().substr(token.offset, token.length);
				const auto end = std::min<std::size_t>(tree.Tokens().size(),
					static_cast<std::size_t>(nodes.FirstToken(function)) +
					nodes.TokenCount(function));
				const int level = isLocal ? options.warnUnusedButSetVariableLevel
				: options.warnUnusedButSetParameterLevel;
				if (!hasReadAfterDeclaration(tokenIndex, static_cast<std::uint32_t>(end), name, level))
				{
					continue;
				}

				const auto position = line_table.Lookup(token.offset);
				const bool warningAsError = isLocal
				? options.errorUnusedButSetVariable : options.errorUnusedButSetParameter;
				const auto warningOption = isLocal
				? (warningAsError ? "-Werror=unused-but-set-variable="
					: "-Wunused-but-set-variable=")
				: (warningAsError ? "-Werror=unused-but-set-parameter="
					: "-Wunused-but-set-parameter=");
				diagnostics.push_back({isLocal ? "semantic/no-unused-but-set-variable"
						: "semantic/no-unused-but-set-parameter",
						(isLocal ? "variable '" : "parameter '") + std::string(name) +
						"' set but not used [" + warningOption + "]",
						token.offset, token.length, position.line, position.column,
						warningAsError ? GrammarDiagnosticSeverity::Error
						: GrammarDiagnosticSeverity::Warning});
			}
		}

		if (options.warnUnusedValue)
		{
			for (std::size_t statement = 0; statement < nodes.size(); ++statement)
			{
				if (nodes.Kind(statement) != GrammarKind::ExpressionStatement)
				{
					continue;
				}

				const auto first = nodes.FirstToken(statement);
				const auto end = std::min<std::size_t>(tree.Tokens().size(),
					static_cast<std::size_t>(first) + nodes.TokenCount(statement));
				if (first >= end)
				{
					continue;
				}

				bool hasCall = false;
				for (std::size_t child = statement + 1;
					child < nodes.SubtreeEnd(statement); ++child)
				{
					if (nodes.Kind(child) == GrammarKind::CallExpression)
					{
						hasCall = true;
						break;
					}
				}

				if (hasCall)
				{
					continue;
				}

				bool hasSideEffect = false;
				bool castsToVoid   = false;
				for (std::size_t tokenIndex = first; tokenIndex < end; ++tokenIndex)
				{
					const auto& token   = tree.Tokens()[tokenIndex];
					const auto spelling = tree.Source().substr(token.offset, token.length);
					if (spelling == "{" || spelling == "}" || spelling == "new" ||
						spelling == "delete" || spelling == "throw" || spelling == "co_await" ||
						spelling == "co_yield" || spelling == "asm" || spelling == "++" ||
						spelling == "--" || spelling == "=" || spelling == "+=" ||
						spelling == "-=" || spelling == "*=" || spelling == "/=" ||
						spelling == "%=" || spelling == "&=" || spelling == "|=" ||
						spelling == "^=" || spelling == "<<=" || spelling == ">>=")
					{
						hasSideEffect = true;
						break;
					}

					if (spelling == "(")
					{
						auto typeToken = tokenIndex + 1;
						while (typeToken < end &&
							(tree.Tokens()[typeToken].kind == TokenKind::Whitespace ||
							tree.Tokens()[typeToken].kind == TokenKind::LineComment ||
							tree.Tokens()[typeToken].kind == TokenKind::BlockComment))
						{
							++typeToken;
						}

						auto closeToken = typeToken + 1;
						while (closeToken < end &&
							(tree.Tokens()[closeToken].kind == TokenKind::Whitespace ||
							tree.Tokens()[closeToken].kind == TokenKind::LineComment ||
							tree.Tokens()[closeToken].kind == TokenKind::BlockComment))
						{
							++closeToken;
						}

						if (typeToken < end && closeToken < end &&
							tree.Source().substr(tree.Tokens()[typeToken].offset,
							tree.Tokens()[typeToken].length) == "void" &&
							tree.Source().substr(tree.Tokens()[closeToken].offset,
							tree.Tokens()[closeToken].length) == ")")
						{
							castsToVoid = true;
						}
					}
				}

				if (hasSideEffect || castsToVoid)
				{
					continue;
				}

				const auto& token   = tree.Tokens()[first];
				const auto position = line_table.Lookup(token.offset);
				const auto warningOption = options.errorUnusedValue
				? "-Werror=unused-value" : "-Wunused-value";
				diagnostics.push_back({"semantic/no-unused-value",
						"statement has no effect [" + std::string(warningOption) + "]",
						token.offset, token.length, position.line, position.column,
						options.errorUnusedValue ? GrammarDiagnosticSeverity::Error
						: GrammarDiagnosticSeverity::Warning});
			}
		}

		if (options.warnInitSelf)
		{
			for (std::size_t nameNode = 0; nameNode < nodes.size(); ++nameNode)
			{
				if (nodes.Kind(nameNode) != GrammarKind::DeclaredName)
				{
					continue;
				}

				const auto nameIndex = nodes.FirstToken(nameNode);
				if (nameIndex >= tree.Tokens().size() ||
					tree.Tokens()[nameIndex].kind != TokenKind::Identifier)
				{
					continue;
				}

				std::size_t declaration = nodes.size();
				std::size_t function    = nodes.size();
				for (std::size_t parent = nodes.Parent(nameNode), steps = 0;
					parent < nodes.size() && steps < nodes.size(); ++steps)
				{
					if (nodes.Kind(parent) == GrammarKind::DeclarationStatement)
					{
						declaration = parent;
					}

					if (nodes.Kind(parent) == GrammarKind::FunctionDefinition ||
						nodes.Kind(parent) == GrammarKind::LambdaExpression)
					{
						function = parent;
						break;
					}

					const auto next = nodes.Parent(parent);
					if (next == parent)
					{
						break;
					}

					parent = next;
				}

				if (declaration >= nodes.size() || function >= nodes.size())
				{
					continue;
				}

				const auto declarationEnd = std::min<std::size_t>(tree.Tokens().size(),
					static_cast<std::size_t>(nodes.FirstToken(declaration)) +
					nodes.TokenCount(declaration));
				const auto& nameToken = tree.Tokens()[nameIndex];
				const auto name       = tree.Source().substr(nameToken.offset, nameToken.length);
				bool selfInitialized  = false;
				bool initializerSeen  = false;
				for (std::size_t tokenIndex = nameIndex + 1;
					tokenIndex < declarationEnd; ++tokenIndex)
				{
					const auto& token   = tree.Tokens()[tokenIndex];
					const auto spelling = tree.Source().substr(token.offset, token.length);
					if (!initializerSeen && spelling == "=")
					{
						initializerSeen = true;
						continue;
					}

					if (spelling == "," || spelling == ";")
					{
						break;
					}

					if (initializerSeen && token.kind == TokenKind::Identifier &&
						tree.Source().substr(token.offset, token.length) == name)
					{
						selfInitialized = true;
						break;
					}
				}

				if (!selfInitialized)
				{
					continue;
				}

				const auto position = line_table.Lookup(nameToken.offset);
				const auto warningOption = options.errorUninitialized
				? "-Werror=uninitialized" : "-Wuninitialized";
				diagnostics.push_back({"semantic/uninitialized-self-init",
						"'" + std::string(name) + "' is used uninitialized [" + warningOption + "]",
						nameToken.offset, nameToken.length, position.line, position.column,
						options.errorUninitialized ? GrammarDiagnosticSeverity::Error
						: GrammarDiagnosticSeverity::Warning});
			}
		}

		if (options.warnUninitialized)
		{
			const auto& model     = getModel();
			const auto& types     = getTypes();
			const auto flow       = Flow::Build(types);
			const auto& functions = flow.Functions();
			const auto& blocks    = flow.Blocks();
			const auto& events    = flow.Events();
			const auto& symbols   = model.Symbols();

			for (FunctionId function = 0; function < functions.Size(); ++function)
			{
				if (functions.complete[function] == 0)
				{
					continue;
				}

				const auto firstBlock = functions.first_block[function];
				const auto blockCount = functions.block_count[function];
				const auto reachable  = flow.ReachableSet(function);
				std::vector<std::vector<BlockId>> predecessors(blockCount);
				for (BlockId block = firstBlock; block < firstBlock + blockCount; ++block)
				{
					for (const auto successor : flow.Successors(block))
					{
						if (successor >= firstBlock && successor - firstBlock < blockCount)
						{
							predecessors[successor - firstBlock].push_back(block);
						}
					}
				}

				for (SymbolId symbol = 0; symbol < symbols.Size(); ++symbol)
				{
					if (flow.OwnerOf(symbol) != function ||
						symbols.kind[symbol] != SymbolKind::Variable)
					{
						continue;
					}

					bool hasUninitializedDeclaration = false;
					bool escaped                     = false;
					for (const auto event : flow.EventsOf(symbol))
					{
						hasUninitializedDeclaration = hasUninitializedDeclaration ||
							events.kind[event] == EventKind::Uninit;
						escaped = escaped || events.kind[event] == EventKind::Escape;
					}

					if (!hasUninitializedDeclaration || escaped)
					{
						continue;
					}

					std::vector<std::uint8_t> initializedIn(blockCount, 0);
					std::vector<std::uint8_t> initializedOut(blockCount, 0);
					std::vector<std::uint8_t> definitelyInitializedIn(blockCount, 1);
					std::vector<std::uint8_t> definitelyInitializedOut(blockCount, 1);
					const auto entry = functions.entry[function];
					if (entry < firstBlock || entry - firstBlock >= blockCount)
					{
						continue;
					}

					for (std::size_t iteration = 0; iteration <= blockCount; ++iteration)
					{
						bool changed = false;
						for (std::size_t relative = 0; relative < blockCount; ++relative)
						{
							if (relative >= reachable.size() || reachable[relative] == 0)
							{
								continue;
							}

							std::uint8_t state         = 0;
							std::uint8_t definiteState = 1;
							if (relative == entry - firstBlock)
							{
								state         = 0;
								definiteState = 0;
							}
							else if (predecessors[relative].empty())
							{
								state         = 0;
								definiteState = 0;
							}
							else
							{
								for (const auto predecessor : predecessors[relative])
								{
									const auto predecessorRelative = predecessor - firstBlock;
									if (predecessorRelative >= reachable.size() ||
										reachable[predecessorRelative] == 0)
									{
										continue;
									}

									state |= initializedOut[predecessorRelative];
									definiteState &= definitelyInitializedOut[predecessorRelative];
								}
							}

							const auto previousIn             = initializedIn[relative];
							const auto previousOut            = initializedOut[relative];
							const auto previousDefinitelyIn   = definitelyInitializedIn[relative];
							const auto previousDefinitelyOut  = definitelyInitializedOut[relative];
							initializedIn[relative]           = state;
							definitelyInitializedIn[relative] = definiteState;
							for (std::size_t event = blocks.first_event[firstBlock + relative];
								event < blocks.first_event[firstBlock + relative] +
								blocks.event_count[firstBlock + relative]; ++event)
							{
								if (events.symbol[event] != symbol)
								{
									continue;
								}

								if (events.kind[event] == EventKind::Init ||
									events.kind[event] == EventKind::Write)
								{
									state         = 1;
									definiteState = 1;
								}
								else if (events.kind[event] == EventKind::Uninit)
								{
									state         = 0;
									definiteState = 0;
								}
							}

							initializedOut[relative]           = state;
							definitelyInitializedOut[relative] = definiteState;
							changed = changed || previousIn != initializedIn[relative] ||
								previousOut != initializedOut[relative] ||
								previousDefinitelyIn != definitelyInitializedIn[relative] ||
								previousDefinitelyOut != definitelyInitializedOut[relative];
						}

						if (!changed)
						{
							break;
						}
					}

					bool reported = false;
					for (std::size_t relative = 0; relative < blockCount; ++relative)
					{
						if (relative >= reachable.size() || reachable[relative] == 0)
						{
							continue;
						}

						auto state         = initializedIn[relative];
						auto definiteState = definitelyInitializedIn[relative];
						const auto block   = firstBlock + relative;
						for (std::size_t event = blocks.first_event[block];
							event < blocks.first_event[block] + blocks.event_count[block]; ++event)
						{
							if (events.symbol[event] != symbol)
							{
								continue;
							}

							const auto kind = events.kind[event];
							if ((kind == EventKind::Read || kind == EventKind::Modify) &&
								(state == 0 || definiteState == 0) && !reported)
							{
								const auto tokenIndex = events.token[event];
								if (tokenIndex < tree.Tokens().size())
								{
									const auto& token             = tree.Tokens()[tokenIndex];
									const auto name               = model.Names().Text(symbols.name[symbol]);
									const auto position           = line_table.Lookup(token.offset);
									const bool maybeUninitialized = state != 0 && definiteState == 0;
									const bool isError = maybeUninitialized
									? options.errorMaybeUninitialized : options.errorUninitialized;
									const auto warningOption = maybeUninitialized
									? (isError ? "-Werror=maybe-uninitialized" : "-Wmaybe-uninitialized")
									: (isError ? "-Werror=uninitialized" : "-Wuninitialized");
									diagnostics.push_back({maybeUninitialized
											? "semantic/maybe-uninitialized-variable"
											: "semantic/uninitialized-variable",
											"'" + std::string(name) + "' is used uninitialized [" +
											warningOption + "]",
											token.offset, token.length, position.line, position.column,
											isError ? GrammarDiagnosticSeverity::Error
											: GrammarDiagnosticSeverity::Warning});
									reported = true;
								}
							}

							if (kind == EventKind::Init || kind == EventKind::Write)
							{
								state         = 1;
								definiteState = 1;
							}
							else if (kind == EventKind::Uninit)
							{
								state         = 0;
								definiteState = 0;
							}
						}
					}
				}
			}
		}

		std::stable_sort(diagnostics.begin(), diagnostics.end(),
			[](const SemanticDiagnostic& left, const SemanticDiagnostic& right)
			{
				return left.offset < right.offset;
			});
		return diagnostics;
	}

	std::vector<SemanticDiagnostic> SemanticAnalyzer::AnalyzeUnusedLocalsImpl(
		std::string_view source,
		const std::vector<Token>& lexed,
		const PreprocessorResult& preprocessing,
		const CompileCommand* command) const
	{
		std::vector<SignificantToken> tokens;
		tokens.reserve(lexed.size());
		std::vector<std::string_view> views;
		views.reserve(lexed.size());
		std::size_t active_cursor = 0;
		for (const auto& token : lexed)
		{
			while (active_cursor < preprocessing.active_ranges.size() &&
				preprocessing.active_ranges[active_cursor].offset +
				preprocessing.active_ranges[active_cursor].length <=
				token.offset)
			{
				++active_cursor;
			}

			const bool active =
				active_cursor < preprocessing.active_ranges.size() &&
				preprocessing.active_ranges[active_cursor].offset <= token.offset &&
				token.offset < preprocessing.active_ranges[active_cursor].offset +
				preprocessing.active_ranges[active_cursor].length;
			if (!active)
			{
				continue;
			}

			if (token.kind != TokenKind::Whitespace && token.kind != TokenKind::LineComment &&
				token.kind != TokenKind::BlockComment)
			{
				tokens.push_back(
					{source.substr(token.offset, token.length), token.kind, token.offset});
				views.push_back(source.substr(token.offset, token.length));
			}
		}

		const auto known_types = CollectTypeNamesFromViews(views, command);
		struct ScopeFrame
		{
			bool class_body;
			bool function_root;
			std::size_t previous_function;
		};

		std::vector<ScopeFrame> scopes;
		std::vector<std::size_t> function_ids(tokens.size(), 0);
		std::size_t function_id      = 0;
		std::size_t next_function_id = 1;
		std::size_t class_depth      = 0;
		for (std::size_t i = 0; i < tokens.size(); ++i)
		{
			const auto text = tokens[i].text;
			function_ids[i] = function_id;
			if (text == "{")
			{
				const bool class_body = IsClassBody(tokens, i);
				const bool function_root =
					!class_body && function_id == 0 && IsFunctionBody(tokens, i);
				scopes.push_back({class_body, function_root, function_id});
				if (class_body)
				{
					++class_depth;
				}

				if (function_root)
				{
					function_id = next_function_id++;
				}
			}
			else if (text == "}" && !scopes.empty())
			{
				const auto frame = scopes.back();
				scopes.pop_back();
				if (frame.class_body && class_depth > 0)
				{
					--class_depth;
				}

				if (frame.function_root)
				{
					function_id = frame.previous_function;
				}
			}

			(void) class_depth;
		}

		std::vector<SemanticDiagnostic> diagnostics;
		LineTable line_table;
		line_table.Build(source);
		for (std::size_t i = 0; i < tokens.size(); ++i)
		{
			if (function_ids[i] == 0 || tokens[i].kind != TokenKind::Identifier)
			{
				continue;
			}

			std::size_t declaration_start = i;
			while (declaration_start > 0 && IsModifier(tokens[declaration_start - 1].text))
			{
				--declaration_start;
			}

			if (declaration_start > 0)
			{
				const auto previous = tokens[declaration_start - 1].text;
				if (previous != ";" && previous != "{" && previous != "}")
				{
					continue;
				}
			}
			else if (declaration_start != 0)
			{
				continue;
			}

			if (!known_types.contains(std::string(tokens[i].text)))
			{
				continue;
			}

			std::size_t name_index = i + 1;
			while (name_index < tokens.size() &&
				(tokens[name_index].text == "*" || tokens[name_index].text == "&" ||
				tokens[name_index].text == "&&" || tokens[name_index].text == "const"))
			{
				++name_index;
			}

			if (name_index >= tokens.size() || tokens[name_index].kind != TokenKind::Identifier ||
				function_ids[name_index] != function_ids[i])
			{
				continue;
			}

			const auto following =
				name_index + 1 < tokens.size() ? tokens[name_index + 1].text : std::string_view {};
			if (following != "=" && following != ";" && following != "[")
			{
				continue;
			}

			const std::string_view name = tokens[name_index].text;
			bool used                   = false;
			for (std::size_t j = name_index + 1;
				j < tokens.size() && function_ids[j] == function_ids[i]; ++j)
			{
				if (tokens[j].kind == TokenKind::Identifier && tokens[j].text == name)
				{
					used = true;
					break;
				}
			}

			if (!used)
			{
				const auto position = line_table.Lookup(tokens[name_index].offset);
				diagnostics.push_back(
					{"semantic/no-unused-local",
						"local variable '" + std::string(name) + "' is never used",
						tokens[name_index].offset, name.size(), position.line, position.column});
			}
		}

		return diagnostics;
	}

} // namespace heimdall
