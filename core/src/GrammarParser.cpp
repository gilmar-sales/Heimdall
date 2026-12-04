#include "detail/GrammarParser.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory_resource>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <Heimdall/Lexer.hpp>
#include <Heimdall/MacroExpander.hpp>
#include <Heimdall/ParseTree.hpp>

namespace heimdall
{

	namespace
	{
		constexpr int kTwo                     = 2;
		constexpr int kThree                   = 3;
		constexpr int kFour                    = 4;
		constexpr int kFive                    = 5;
		constexpr int kSix                     = 6;
		constexpr int kSeven                   = 7;
		constexpr int kEight                   = 8;
		constexpr int kNine                    = 9;
		constexpr int kTen                     = 10;
		constexpr int kEleven                  = 11;
		constexpr int kTwelve                  = 12;
		constexpr int kThirteen                = 13;
		constexpr int kFourteen                = 14;
		constexpr int kScratchBytes            = 32768;
		constexpr std::size_t kMaxGrammarDepth = 256;

		class DepthGuard
		{
		public:
			explicit DepthGuard(std::size_t& depth) noexcept: mDepth(depth)
			{
				++mDepth;
			}

			~DepthGuard()
			{
				--mDepth;
			}

		private:
			std::size_t& mDepth;
		};

		constexpr std::uint64_t kMacroHashMix = 1099511628211ull;

		// Predefined macros that only decorate a declaration (`_GLIBCXX_NOEXCEPT`,
		// `EXPORT`, `[[nodiscard]]` wrappers) or open/close a namespace
		// (`_GLIBCXX_BEGIN_NAMESPACE_CXX11` -> `namespace __cxx11 {`). The grammar
		// does not expand macros, so these identifiers would otherwise glue onto
		// the neighbouring declaration and hide its members. They are dropped from
		// the significant-token view; the tokens stay in the tree.
		// `nestedDecoration` answers for other macros named in the body (`GUARDED_BY(x)` ->
		// `THREAD_ANNOTATION_ATTRIBUTE__(guarded_by(x))`); null when unknown.
		bool IsDecorationText(
			std::string_view value,
			const std::function<bool(std::string_view) > & nestedDecoration)
		{
			const std::vector<Token> tokens = Lexer(value).Lex();
			static constexpr std::string_view allowed[] = {
				"noexcept", "constexpr", "consteval", "constinit", "inline",
				"const", "volatile", "static", "explicit", "extern",
				"__inline", "__inline__", "__attribute__", "__declspec", "__extension__",
				"__restrict", "__restrict__", "__const", "__volatile__", "alignas",
				"nodiscard", "__nodiscard__", "deprecated", "__deprecated__", "_Pragma",
				"__pragma"
			};
			int nest             = 0;
			bool opens_namespace = false;
			bool saw_brace       = false;
			// The previous top-level word may take an argument list (`__attribute__((x))`);
			// any other parenthesis at top level makes the body an expression (`(*errno_fn())`).
			bool takes_arguments = false;
			for (const auto& token : tokens)
			{
				if (token.kind == TokenKind::Whitespace || token.kind == TokenKind::LineComment ||
					token.kind == TokenKind::BlockComment)
				{
					continue;
				}

				const std::string_view text = value.substr(token.offset, token.length);
				if (token.kind == TokenKind::Punctuation)
				{
					if (text == "(" || text == "[")
					{
						if (text == "(" && nest == 0 && !takes_arguments)
						{
							return false;
						}

						++nest;
					}
					else if (text == ")" || text == "]")
					{
						--nest;
					}
					else if (nest == 0 && (text == "{" || text == "}"))
					{
						saw_brace = true;
					}
					else if (nest == 0 && text != "[[" && text != "]]")
					{
						return false;
					}

					takes_arguments = false;
					continue;
				}

				if (token.kind != TokenKind::Identifier)
				{
					if (nest > 0)
					{
						continue;
					}

					return false;
				}

				if (nest > 0)
				{
					continue;
				}

				if (text == "namespace")
				{
					opens_namespace = true;
					takes_arguments = false;
					continue;
				}

				const bool known = std::find(std::begin(allowed), std::end(allowed), text) !=
					std::end(allowed) ||
					(nestedDecoration && nestedDecoration(text));
				if (!known && !(opens_namespace && !saw_brace))
				{
					return false;
				}

				takes_arguments = known;
			}

			// Braces are only decoration when they belong to a namespace open/close.
			return !saw_brace || opens_namespace ||
				value.find_first_not_of(" 	}") == std::string_view::npos;
		}

		bool IsDecorationMacro(std::string_view value)
		{
			return IsDecorationText(value, {});
		}

	} // namespace

	class GrammarParser
	{
	public:
		GrammarParser(
			ParseTree& tree,
			const PreprocessorResult& preprocessing,
			std::stop_token stop,
			const Preprocessor::MacroMap* macros,
			const ParseReuse* reuse,
			const TypeNameOracle* type_names,
			const MacroResolver* resolver) :
			m_tree(tree), m_stop(std::move(stop)), m_reuse(reuse), m_oracle(type_names),
			m_resolver(resolver)
		{
			m_names_hash = type_names != nullptr ? type_names->Fingerprint() : 0;
			if (resolver != nullptr)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ resolver->Fingerprint();
			}

			if (tree.mWarnDanglingElse)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x9E3779B97F4A7C15ULL;
			}

			if (tree.mErrorDanglingElse)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xD1B54A32D192ED03ULL;
			}

			if (tree.mWarnParentheses)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x94D049BB133111EBULL;
			}

			if (tree.mErrorParentheses)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xBF58476D1CE4E5B9ULL;
			}

			if (tree.mWarnLogicalNotParentheses)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x632BE59BD9B4E019ULL;
			}

			if (tree.mErrorLogicalNotParentheses)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x8CB92BA72F3D8DD7ULL;
			}

			if (tree.mWarnLogicalOp)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xDB4F0B9175AE2165ULL;
			}

			if (tree.mErrorLogicalOp)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xBBE0563303A4615FULL;
			}

			if (tree.mWarnSwitchDefault)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xA24BAED4963EE407ULL;
			}

			if (tree.mErrorSwitchDefault)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x9FB21C651E98DF25ULL;
			}

			if (tree.mWarnEmptyBody)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xB7E151628AED2A6BULL;
			}

			if (tree.mErrorEmptyBody)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xC6EF372FE94F82BEULL;
			}

			if (tree.mWarnMisleadingIndentation)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xA0761D6478BD642FULL;
			}

			if (tree.mErrorMisleadingIndentation)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xE7037ED1A0B428DBULL;
			}

			if (tree.mWarnImplicitFallthrough)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x8EBC6AF09C88C6E3ULL;
			}

			if (tree.mErrorImplicitFallthrough)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x589965CC75374CC3ULL;
			}

			if (tree.mWarnUndef)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xF1357AEA2E62A9C5ULL;
			}

			if (tree.mErrorUndef)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xC6BC279692B5CC83ULL;
			}

			if (tree.mWarnMultichar)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xA54FF53A5F1D36F1ULL;
			}

			if (tree.mErrorMultichar)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x510E527FADE682D1ULL;
			}

			if (tree.mWarnComment)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x3C6EF372FE94F82BULL;
			}

			if (tree.mErrorComment)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xA54FF53A5F1D36F1ULL;
			}

			if (tree.mWarnTrigraphs)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x9B05688C2B3E6C1FULL;
			}

			if (tree.mErrorTrigraphs)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x1F83D9ABFB41BD6BULL;
			}

			if (tree.mWarnSizeofPointerDiv)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x5BE0CD19137E2179ULL;
			}

			if (tree.mErrorSizeofPointerDiv)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xCBBB9D5DC1059ED8ULL;
			}

			if (tree.mWarnSizeofArrayDiv)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x629A292A367CD507ULL;
			}

			if (tree.mErrorSizeofArrayDiv)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x9159015A3070DD17ULL;
			}

			if (tree.mWarnMemsetTransposedArgs)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xD807AA98A3030242ULL;
			}

			if (tree.mErrorMemsetTransposedArgs)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x12835B0145706FBEULL;
			}

			if (tree.mWarnMemsetEltSize)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x243F6A8885A308D3ULL;
			}

			if (tree.mErrorMemsetEltSize)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x13198A2E03707344ULL;
			}

			if (tree.mWarnSizeofPointerMemaccess)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xA4093822299F31D0ULL;
			}

			if (tree.mErrorSizeofPointerMemaccess)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x082EFA98EC4E6C89ULL;
			}

			if (tree.mWarnSizeofArrayArgument)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x452821E638D01377ULL;
			}

			if (tree.mErrorSizeofArrayArgument)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xBE5466CF34E90C6CULL;
			}

			if (tree.mWarnArrayCompare)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xC0AC29B7C97C50DDULL;
			}

			if (tree.mErrorArrayCompare)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x3F84D5B5B5470917ULL;
			}

			if (tree.mWarnXorUsedAsPow)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x9216D5D98979FB1BULL;
			}

			if (tree.mErrorXorUsedAsPow)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xD1310BA698DFB5ACULL;
			}

			if (tree.mWarnBoolOperation)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x2FFD72DBD01ADFB7ULL;
			}

			if (tree.mErrorBoolOperation)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xB8E1AFED6A267E96ULL;
			}

			if (tree.mWarnPessimizingMove)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0xBA7C9045F12C7F99ULL;
			}

			if (tree.mErrorPessimizingMove)
			{
				m_names_hash = m_names_hash * kMacroHashMix ^ 0x24A19947B3916CF7ULL;
			}

			// identifier text -> "is a decoration macro", memoized per parse
			std::unordered_map<std::string_view, bool> decoration;
			for (const auto& diagnostic : preprocessing.diagnostics)
			{
				if (diagnostic.code == "preprocessor/undefined-in-if")
				{
					if (!tree.mWarnUndef)
					{
						continue;
					}

					const bool asError = tree.mErrorUndef;
					tree.m_diagnostics.push_back({diagnostic.offset,
							diagnostic.message +(asError ? " [-Werror=undef]" : " [-Wundef]"),
							asError ? GrammarDiagnosticSeverity::Error : GrammarDiagnosticSeverity::Warning,
							diagnostic.code});
					continue;
				}

				tree.m_diagnostics.push_back({diagnostic.offset, diagnostic.message});
			}

			std::size_t active_cursor    = 0;
			std::size_t directive_cursor = 0;
			const auto& tokens           = tree.Tokens();
			const auto significantCount =
				std::count_if(tokens.begin(), tokens.end(),
				[](const Token& token)
				{
					return token.kind != TokenKind::Whitespace &&
					token.kind != TokenKind::LineComment &&
					token.kind != TokenKind::BlockComment;
				});
			m_sig.reserve(static_cast<std::size_t>(significantCount));
			for (std::size_t i = 0; i < tree.Tokens().size(); ++i)
			{
				if (m_stop.stop_requested())
				{
					tree.m_cancelled = true;
					return;
				}

				const auto& token = tree.Tokens()[i];
				while (active_cursor < preprocessing.active_ranges.size() &&
					preprocessing.active_ranges[active_cursor].offset +
					preprocessing.active_ranges[active_cursor].length <=
					token.offset)
				{
					++active_cursor;
				}

				while (directive_cursor < preprocessing.directives.size() &&
					preprocessing.directives[directive_cursor].offset +
					preprocessing.directives[directive_cursor].length <=
					token.offset)
				{
					++directive_cursor;
				}

				const bool active =
					active_cursor < preprocessing.active_ranges.size() &&
					preprocessing.active_ranges[active_cursor].offset <= token.offset;
				const bool directive =
					directive_cursor < preprocessing.directives.size() &&
					preprocessing.directives[directive_cursor].offset <= token.offset;
				if ((active || directive) && token.kind != TokenKind::Whitespace &&
					token.kind != TokenKind::LineComment && token.kind != TokenKind::BlockComment)
				{
					if (resolver != nullptr && !directive && token.kind == TokenKind::Identifier &&
						token.tok == Tok::None)
					{
						const std::size_t last = DecorationEnd(tree, i);
						if (last != Invalid)
						{
							if (tree.m_decoration.empty())
							{
								tree.m_decoration.assign(tree.Tokens().size(), false);
							}

							for (std::size_t k = i; k <= last; ++k)
							{
								tree.m_decoration[k] = true;
							}

							i = last;
							continue;
						}
					}

					if (resolver == nullptr && macros != nullptr &&
						(!macros->empty() ||!preprocessing.local_macros.empty()) && !directive &&
						token.kind == TokenKind::Identifier)
					{
						const std::string_view word =
							tree.m_source.substr(token.offset, token.length);
						auto cached = decoration.find(word);
						if (cached == decoration.end())
						{
							const auto local = preprocessing.local_macros.find(std::string(word));
							const auto found = macros->find(word);
							const bool is_decoration =
								local != preprocessing.local_macros.end()
							? IsDecorationMacro(local->second)
							: found != macros->end() && IsDecorationMacro(found->second);
							cached = decoration.emplace(word, is_decoration).first;
						}

						if (cached->second)
						{
							if (tree.m_decoration.empty())
							{
								tree.m_decoration.assign(tree.Tokens().size(), false);
							}

							tree.m_decoration[i] = true;
							continue;
						}
					}

					m_sig.push_back(static_cast<std::uint32_t>(i));
				}
			}

			m_sig_tok.reserve(m_sig.size());
			for (const std::size_t token_index : m_sig)
			{
				m_sig_tok.push_back(tree.Tokens()[token_index].tok);
			}

			m_match.resize(m_sig.size(), Invalid);

			std::pmr::vector<std::uint32_t> stack(&m_scratch);
			for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(m_sig.size()); ++i)
			{
				if (m_stop.stop_requested())
				{
					tree.m_cancelled = true;
					return;
				}

				const Tok t = m_sig_tok[i];
				if (t == Tok::LParen || t == Tok::LBracket || t == Tok::LBrace)
				{
					stack.push_back(i);
				}
				else if (t == Tok::RParen || t == Tok::RBracket || t == Tok::RBrace)
				{
					if (!stack.empty() && Closes(m_sig_tok[stack.back()], t))
					{
						m_match[i]            = stack.back();
						m_match[stack.back()] = i;
						stack.pop_back();
					}
					else if (!stack.empty())
					{
						std::size_t found = stack.size();
						for (std::size_t k = stack.size(); k > 0; --k)
						{
							if (Closes(m_sig_tok[stack[k - 1]], t))
							{
								found = k - 1;
								break;
							}
						}

						if (found < stack.size())
						{
							for (std::size_t k = found + 1; k < stack.size(); ++k)
							{
								const std::uint32_t open_tok = m_sig[stack[k]];
								tree.m_diagnostics.push_back(
									{tree.Tokens()[open_tok].offset, "unclosed delimiter"});
							}

							m_match[i]            = stack[found];
							m_match[stack[found]] = i;
							stack.erase(stack.begin() + static_cast<std::ptrdiff_t>(found),
								stack.end());
						}
					}
				}
			}

			for (std::uint32_t open = 0; open < m_sig.size(); ++open)
			{
				if (m_sig_tok[open] != Tok::LBrace || m_match[open] == Invalid)
				{
					continue;
				}

				const auto close    = m_match[open];
				bool has_designator = false;
				for (auto position = open + 1; position < close; ++position)
				{
					const Tok current = m_sig_tok[position];
					if ((current == Tok::LParen || current == Tok::LBracket ||
						current == Tok::LBrace) && m_match[position] != Invalid)
					{
						position = m_match[position];
						continue;
					}

					const bool designator_start = position == open + 1 ||
						m_sig_tok[position - 1] == Tok::Comma;
					if (current == Tok::Dot && designator_start && position + 2 < close &&
						tree.Tokens()[m_sig[position + 1]].kind == TokenKind::Identifier &&
						m_sig_tok[position + 2] == Tok::Eq)
					{
						has_designator = true;
					}
					else if (current == Tok::Semi && has_designator)
					{
						tree.m_diagnostics.push_back({
								tree.Tokens()[m_sig[position]].offset,
								"expected '}' before ';' token [-Wtemplate-body]"});
						break;
					}
				}
			}

			const auto addOptionDiagnostic = [&tree](
				std::size_t offset, std::string message, std::string code, bool enabled,
				bool asError, std::string_view option)
			{
				if (!enabled)
				{
					return;
				}

				message += asError ? " [-Werror=" : " [-W";
				message += option;
				message += "]";
				tree.m_diagnostics.push_back({offset, std::move(message),
						asError ? GrammarDiagnosticSeverity::Error : GrammarDiagnosticSeverity::Warning,
						std::move(code)});
			};

			for (const auto& token : tree.Tokens())
			{
				const std::string_view text = tree.m_source.substr(token.offset, token.length);
				if (token.kind == TokenKind::CharacterLiteral && text.size() >= 4 &&
					text.front() == '\'' && text.back() == '\'')
				{
					const auto body = text.substr(1, text.size() - 2);
					if (body.size() > 1 && body.front() != '\\')
					{
						addOptionDiagnostic(token.offset,
							"multi-character character constant", "syntax/multichar", tree.mWarnMultichar,
							tree.mErrorMultichar, "multichar");
					}
				}

				if (token.kind == TokenKind::LineComment || token.kind == TokenKind::BlockComment)
				{
					if (tree.mWarnComment && token.kind == TokenKind::BlockComment)
					{
						const auto nested = text.find("/*", 2);
						if (nested != std::string_view::npos)
						{
							addOptionDiagnostic(token.offset + nested, "'/*' within comment",
								"syntax/comment", true, tree.mErrorComment, "comment");
						}
					}

					if (tree.mWarnComment && token.kind == TokenKind::LineComment &&
						text.find('\\') != std::string_view::npos)
					{
						addOptionDiagnostic(token.offset, "multi-line comment", "syntax/comment", true,
							tree.mErrorComment, "comment");
					}
				}

				if (!tree.mWarnTrigraphs || token.kind == TokenKind::LineComment ||
					token.kind == TokenKind::BlockComment)
				{
					continue;
				}

				static constexpr std::string_view trigraphs[] = {
					"?" "?=", "?" "?/", "?" "?'", "?" "?(", "?" "?)", "?" "?!",
					"?" "?<", "?" "?>", "?" "?-"};
				for (const auto trigraph : trigraphs)
				{
					const auto at = text.find(trigraph);
					if (at != std::string_view::npos)
					{
						addOptionDiagnostic(token.offset + at,
							"trigraph '" + std::string(trigraph) +
							"' ignored, use '-trigraphs' to enable",
							"syntax/trigraphs", true, tree.mErrorTrigraphs, "trigraphs");
						break;
					}
				}
			}

			if (tree.mWarnUninitialized && tree.mWarnInitSelf)
			{
				static constexpr std::string_view typeKeywords[] = {
					"auto", "bool", "char", "char8_t", "char16_t", "char32_t", "double", "float",
					"int", "long", "short", "signed", "unsigned", "wchar_t"};
				for (std::size_t name = 1; name + 2 < m_sig.size(); ++name)
				{
					if (tree.Tokens()[m_sig[name]].kind != TokenKind::Identifier ||
						!Is(name + 1, "=") || Text(name + 2) != Text(name))
					{
						continue;
					}

					bool hasType = false;
					for (auto prior = name; prior > 0 && !Is(prior - 1, ";") &&
						!Is(prior - 1, "{") && !Is(prior - 1, "}"); --prior)
					{
						if (std::find(std::begin(typeKeywords), std::end(typeKeywords), Text(prior - 1)) !=
							std::end(typeKeywords))
						{
							hasType = true;
							break;
						}
					}

					if (!hasType)
					{
						continue;
					}

					const bool asError = tree.mErrorUninitialized;
					tree.m_diagnostics.push_back({tree.Tokens()[m_sig[name + 2]].offset,
							"'" + std::string(Text(name)) + "' is used uninitialized [" +
							(asError ? "-Werror=uninitialized" : "-Wuninitialized") + "]",
							asError ? GrammarDiagnosticSeverity::Error :
							GrammarDiagnosticSeverity::Warning, "syntax/uninitialized"});
				}
			}

			if (tree.mWarnCharSubscripts)
			{
				std::unordered_set<std::string_view> charNames;
				for (std::size_t type = 0; type + 1 < m_sig.size(); ++type)
				{
					if (!Is(type, "char") ||
						(type > 0 && (Is(type - 1, "unsigned") || Is(type - 1, "signed"))))
					{
						continue;
					}

					auto name = type + 1;
					while (name < m_sig.size() && (Is(name, "const") || Is(name, "volatile")))
					{
						++name;
					}

					if (name < m_sig.size() &&
						tree.Tokens()[m_sig[name]].kind == TokenKind::Identifier &&
						(name + 1 >= m_sig.size() ||
						(!Is(name + 1, "*") && !Is(name + 1, "&"))))
					{
						charNames.insert(Text(name));
					}
				}

				for (std::size_t subscript = 0; subscript + 2 < m_sig.size(); ++subscript)
				{
					if (!Is(subscript, "[") || m_match[subscript] != subscript + 2 ||
						tree.Tokens()[m_sig[subscript + 1]].kind != TokenKind::Identifier ||
						!charNames.contains(Text(subscript + 1)))
					{
						continue;
					}

					const bool asError = tree.mErrorCharSubscripts;
					tree.m_diagnostics.push_back({tree.Tokens()[m_sig[subscript + 1]].offset,
							std::string("array subscript has type 'char' [") +
							(asError ? "-Werror=char-subscripts" : "-Wchar-subscripts") + "]",
							asError ? GrammarDiagnosticSeverity::Error :
							GrammarDiagnosticSeverity::Warning, "syntax/char-subscripts"});
				}
			}

			if (tree.mWarnUnusedValue)
			{
				static constexpr std::string_view declarationWords[] = {
					"alignas", "auto", "bool", "char", "char8_t", "char16_t", "char32_t", "class",
					"const", "double", "enum", "extern", "float", "int", "long", "register",
					"short", "signed", "static", "struct", "typedef", "typename", "union",
					"unsigned", "using", "volatile", "wchar_t"};
				static constexpr std::string_view controlWords[] = {
					"break", "co_return", "continue", "goto", "return"};

				for (std::size_t semicolon = 1; semicolon < m_sig.size(); ++semicolon)
				{
					if (!Is(semicolon, ";"))
					{
						continue;
					}

					bool inForHeader = false;
					for (std::size_t open = 0; open < semicolon; ++open)
					{
						if (Is(open, "for") && Is(open + 1, "(") &&
							m_match[open + 1] > semicolon)
						{
							inForHeader = true;
							break;
						}
					}

					if (inForHeader)
					{
						continue;
					}

					auto begin = semicolon;
					while (begin > 0)
					{
						const auto previous = begin - 1;
						if (Is(previous, ";") || Is(previous, ":"))
						{
							break;
						}

						if (Is(previous, "}") && m_match[previous] != Invalid)
						{
							bool containsStatement = false;
							for (auto token = m_match[previous] + 1; token < semicolon; ++token)
							{
								if (Is(token, ";"))
								{
									containsStatement = true;
									break;
								}
							}

							if (!containsStatement)
							{
								--begin;
								continue;
							}
						}

						if (Is(previous, "{") && m_match[previous] != Invalid &&
							m_match[previous] < semicolon)
						{
							--begin;
							continue;
						}

						if (Is(previous, "{") || Is(previous, "}"))
						{
							break;
						}

						--begin;
					}

					if (begin == semicolon ||(Is(begin, "(") && Is(begin + 1, "void")) ||
						std::find(std::begin(declarationWords), std::end(declarationWords), Text(begin)) !=
						std::end(declarationWords) ||
						std::find(std::begin(controlWords), std::end(controlWords), Text(begin)) !=
						std::end(controlWords))
					{
						continue;
					}

					if (begin + 1 < semicolon &&
						tree.Tokens()[m_sig[begin]].kind == TokenKind::Identifier &&
						tree.Tokens()[m_sig[begin + 1]].kind == TokenKind::Identifier)
					{
						continue;
					}

					bool hasSideEffects = false;
					for (auto expression = begin; expression < semicolon; ++expression)
					{
						const auto previous     = expression > begin ? expression - 1 : Invalid;
						const auto previousText = previous != Invalid ? Text(previous) : std::string_view {};
						if ((Is(expression, "(") && previous != Invalid &&
							tree.Tokens()[m_sig[previous]].kind == TokenKind::Identifier &&
							previousText != "sizeof" && previousText != "alignof" &&
							previousText != "noexcept" && previousText != "decltype") ||
							Is(expression, "++") || Is(expression, "--") ||
							Is(expression, "=") || Is(expression, "+=") || Is(expression, "-=") ||
							Is(expression, "*=") || Is(expression, "/=") || Is(expression, "%=") ||
							Is(expression, "&=") || Is(expression, "|=") || Is(expression, "^=") ||
							Is(expression, "<<=") || Is(expression, ">>=") || Is(expression, "new") ||
							Is(expression, "delete") || Is(expression, "throw") || Is(expression, "co_await") ||
							Is(expression, "co_yield"))
						{
							hasSideEffects = true;
							break;
						}
					}

					if (hasSideEffects)
					{
						continue;
					}

					const bool asError = tree.mErrorUnusedValue;
					tree.m_diagnostics.push_back({tree.Tokens()[m_sig[begin]].offset,
							std::string("statement has no effect [") +
							(asError ? "-Werror=unused-value" : "-Wunused-value") + "]",
							asError ? GrammarDiagnosticSeverity::Error :
							GrammarDiagnosticSeverity::Warning, "syntax/unused-value"});
				}
			}

			if (tree.mWarnAddress)
			{
				for (std::size_t comparison = 1; comparison + 1 < m_sig.size(); ++comparison)
				{
					if (!(Is(comparison, "==") || Is(comparison, "!=")) ||
						(tree.Tokens()[m_sig[comparison - 1]].kind != TokenKind::StringLiteral &&
						tree.Tokens()[m_sig[comparison + 1]].kind != TokenKind::StringLiteral))
					{
						continue;
					}

					const bool asError = tree.mErrorAddress;
					tree.m_diagnostics.push_back({tree.Tokens()[m_sig[comparison]].offset,
							std::string("comparison with string literal results in unspecified behavior [") +
							(asError ? "-Werror=address" : "-Waddress") + "]",
							asError ? GrammarDiagnosticSeverity::Error :
							GrammarDiagnosticSeverity::Warning, "syntax/address"});
				}
			}

			if (tree.mWarnUnusedParameter)
			{
				for (std::size_t open = 1; open < m_sig.size(); ++open)
				{
					const auto precedingName = Text(open - 1);
					if (!Is(open, "(") || m_match[open] == Invalid ||
						!Is(m_match[open] + 1, "{") || m_match[m_match[open] + 1] == Invalid ||
						(!Is(open - 1, ")") &&
						tree.Tokens()[m_sig[open - 1]].kind != TokenKind::Identifier) ||
						precedingName == "if" || precedingName == "for" ||
						precedingName == "while" || precedingName == "switch" ||
						precedingName == "catch" || precedingName == "requires")
					{
						continue;
					}

					const auto close   = m_match[open];
					const auto bodyEnd = m_match[close + 1];
					for (auto segmentBegin = open + 1; segmentBegin < close;)
					{
						auto segmentEnd = segmentBegin;
						while (segmentEnd < close && !Is(segmentEnd, ","))
						{
							if ((Is(segmentEnd, "(") || Is(segmentEnd, "[") ||
								Is(segmentEnd, "{")) && m_match[segmentEnd] != Invalid)
							{
								segmentEnd = m_match[segmentEnd];
							}

							++segmentEnd;
						}

						auto declarationEnd = segmentEnd;
						for (auto token = segmentBegin; token < segmentEnd; ++token)
						{
							if (Is(token, "="))
							{
								declarationEnd = token;
								break;
							}
						}

						auto name = declarationEnd;
						while (name > segmentBegin)
						{
							--name;
							if (tree.Tokens()[m_sig[name]].kind == TokenKind::Identifier)
							{
								break;
							}
						}

						const bool hasType = name > segmentBegin && std::any_of(
							m_sig.begin() + static_cast<std::ptrdiff_t>(segmentBegin),
							m_sig.begin() + static_cast<std::ptrdiff_t>(name),
							[this](std::uint32_t token)
							{
								return m_tree.Tokens()[token].kind == TokenKind::Identifier;
							});
						if (hasType &&
							tree.Tokens()[m_sig[name]].kind == TokenKind::Identifier)
						{
							bool referenced = false;
							for (std::size_t use = close + 2; use < bodyEnd; ++use)
							{
								if (tree.Tokens()[m_sig[use]].kind == TokenKind::Identifier &&
									Text(use) == Text(name))
								{
									referenced = true;
									break;
								}
							}

							if (!referenced)
							{
								const bool asError = tree.mErrorUnusedParameter;
								tree.m_diagnostics.push_back({tree.Tokens()[m_sig[name]].offset,
										"unused parameter '" + std::string(Text(name)) + "' [" +
										(asError ? "-Werror=unused-parameter" :
										"-Wunused-parameter") + "]",
										asError ? GrammarDiagnosticSeverity::Error :
										GrammarDiagnosticSeverity::Warning,
										"syntax/unused-parameter"});
							}
						}

						segmentBegin = segmentEnd + 1;
					}
				}
			}

			if (tree.mWarnUnusedFunction)
			{
				for (std::size_t name = 2; name + 2 < m_sig.size(); ++name)
				{
					if (!Is(name - 2, "static") ||
						tree.Tokens()[m_sig[name]].kind != TokenKind::Identifier ||
						!Is(name + 1, "(") || m_match[name + 1] == Invalid ||
						!Is(m_match[name + 1] + 1, "{") ||
						m_match[m_match[name + 1] + 1] == Invalid)
					{
						continue;
					}

					bool referenced = false;
					for (std::size_t use = 0; use < m_sig.size(); ++use)
					{
						if (use != name && tree.Tokens()[m_sig[use]].kind == TokenKind::Identifier &&
							Text(use) == Text(name))
						{
							referenced = true;
							break;
						}
					}

					if (referenced)
					{
						continue;
					}

					const bool asError           = tree.mErrorUnusedFunction;
					const auto signatureStart    = tree.Tokens()[m_sig[name - 1]].offset;
					const auto signatureEndToken = m_sig[m_match[name + 1]];
					const auto signatureEnd = tree.Tokens()[signatureEndToken].offset +
						tree.Tokens()[signatureEndToken].length;
					const auto signature = tree.Source().substr(
						signatureStart, signatureEnd - signatureStart);
					tree.m_diagnostics.push_back({tree.Tokens()[m_sig[name]].offset,
							"'" + std::string(signature) + "' defined but not used [" +
							(asError ? "-Werror=unused-function" : "-Wunused-function") + "]",
							asError ? GrammarDiagnosticSeverity::Error :
							GrammarDiagnosticSeverity::Warning, "syntax/unused-function"});
				}
			}

			if (tree.mWarnUnusedLocalTypedefs)
			{
				struct FunctionBody
				{
					std::size_t begin;
					std::size_t end;
				};

				std::vector<FunctionBody> functionBodies;
				for (std::size_t open = 1; open < m_sig.size(); ++open)
				{
					if (!Is(open, "{") || m_match[open] == Invalid ||
						!Is(open - 1, ")") || m_match[open - 1] == Invalid)
					{
						continue;
					}

					const auto parameterOpen = m_match[open - 1];
					if (parameterOpen > 0 &&
						tree.Tokens()[m_sig[parameterOpen - 1]].kind == TokenKind::Identifier)
					{
						functionBodies.push_back({open, m_match[open]});
					}
				}

				for (std::size_t keyword = 0; keyword + 2 < m_sig.size(); ++keyword)
				{
					const bool isUsing   = Is(keyword, "using");
					const bool isTypedef = Is(keyword, "typedef");
					if (!isUsing && !isTypedef)
					{
						continue;
					}

					const auto body = std::find_if(functionBodies.begin(), functionBodies.end(),
						[keyword](const FunctionBody& range)
						{
							return range.begin < keyword && keyword < range.end;
						});
					if (body == functionBodies.end())
					{
						continue;
					}

					auto semicolon = keyword + 1;
					while (semicolon < body->end && !Is(semicolon, ";"))
					{
						++semicolon;
					}

					if (semicolon >= body->end || semicolon == keyword + 1)
					{
						continue;
					}

					std::size_t name = isUsing ? keyword + 1 : semicolon - 1;
					if (tree.Tokens()[m_sig[name]].kind != TokenKind::Identifier)
					{
						continue;
					}

					bool referenced = false;
					for (std::size_t use = semicolon + 1; use < body->end; ++use)
					{
						if (tree.Tokens()[m_sig[use]].kind == TokenKind::Identifier &&
							Text(use) == Text(name))
						{
							referenced = true;
							break;
						}
					}

					if (referenced)
					{
						continue;
					}

					const bool asError = tree.mErrorUnusedLocalTypedefs;
					std::string declaration(Text(name));
					if (isUsing)
					{
						const auto firstToken = m_sig[keyword];
						const auto lastToken  = m_sig[semicolon - 1];
						const auto start      = tree.Tokens()[firstToken].offset;
						const auto end = tree.Tokens()[lastToken].offset +
							tree.Tokens()[lastToken].length;
						declaration = tree.Source().substr(start, end - start);
					}

					tree.m_diagnostics.push_back({tree.Tokens()[m_sig[name]].offset,
							"typedef '" + declaration + "' locally defined but not used [" +
							(asError ? "-Werror=unused-local-typedefs" :
							"-Wunused-local-typedefs") + "]",
							asError ? GrammarDiagnosticSeverity::Error :
							GrammarDiagnosticSeverity::Warning, "syntax/unused-local-typedefs"});
				}
			}

			if (tree.mWarnUnusedVariable || tree.mWarnUnusedButSetVariableLevel > 0)
			{
				struct FunctionBody
				{
					std::size_t begin;
					std::size_t end;
				};

				std::vector<FunctionBody> functionBodies;
				for (std::size_t open = 1; open < m_sig.size(); ++open)
				{
					if (!Is(open, "{") || m_match[open] == Invalid || open == 0 ||
						!Is(open - 1, ")") || m_match[open - 1] == Invalid)
					{
						continue;
					}

					const auto parameterOpen = m_match[open - 1];
					if (parameterOpen > 0 &&
						tree.Tokens()[m_sig[parameterOpen - 1]].kind == TokenKind::Identifier)
					{
						functionBodies.push_back({open, m_match[open]});
					}
				}

				static constexpr std::string_view builtinTypes[] = {
					"auto", "bool", "char", "char8_t", "char16_t", "char32_t", "double", "float",
					"int", "long", "short", "signed", "unsigned", "wchar_t"};
				for (std::size_t name = 1; name + 1 < m_sig.size(); ++name)
				{
					if (tree.Tokens()[m_sig[name]].kind != TokenKind::Identifier ||
						!(Is(name + 1, "=") || Is(name + 1, ";") || Is(name + 1, "[") ||
						Is(name + 1, ",") || Is(name + 1, "(")))
					{
						continue;
					}

					auto specifierEnd = name;
					while (specifierEnd > 0 &&
						(Is(specifierEnd - 1, "*") || Is(specifierEnd - 1, "&") ||
						Is(specifierEnd - 1, "&&") || Is(specifierEnd - 1, "const") ||
						Is(specifierEnd - 1, "volatile")))
					{
						--specifierEnd;
					}

					const bool hasBuiltinType = specifierEnd > 0 &&
						std::find(std::begin(builtinTypes), std::end(builtinTypes),
						Text(specifierEnd - 1)) != std::end(builtinTypes);

					if (!hasBuiltinType)
					{
						continue;
					}

					const auto body = std::find_if(
						functionBodies.begin(), functionBodies.end(),[name](const FunctionBody& range)
						{
							return range.begin < name && name < range.end;
						});
					if (body == functionBodies.end())
					{
						continue;
					}

					bool referenced = false;
					bool assigned   = false;
					for (auto use = name + 1; use < body->end; ++use)
					{
						if (tree.Tokens()[m_sig[use]].kind != TokenKind::Identifier ||
							Text(use) != Text(name))
						{
							continue;
						}

						const bool plainAssignment =
							use + 1 < body->end && Is(use + 1, "=");
						const bool increment =
							(use > 0 && (Is(use - 1, "++") || Is(use - 1, "--"))) ||
							(use + 1 < body->end && (Is(use + 1, "++") || Is(use + 1, "--")));
						const bool compoundAssignment = use + 1 < body->end &&
							(Is(use + 1, "+=") || Is(use + 1, "-=") || Is(use + 1, "*=") ||
							Is(use + 1, "/=") || Is(use + 1, "%=") || Is(use + 1, "&=") ||
							Is(use + 1, "|=") || Is(use + 1, "^=") || Is(use + 1, "<<=") ||
							Is(use + 1, ">>="));

						if (tree.mWarnUnusedButSetVariableLevel > 0 &&
							(plainAssignment ||
							(increment && tree.mWarnUnusedButSetVariableLevel >= 2) ||
							(compoundAssignment && tree.mWarnUnusedButSetVariableLevel >= 3)))
						{
							assigned = true;
						}
						else
						{
							referenced = true;
							break;
						}
					}

					if (referenced ||(!tree.mWarnUnusedVariable && !assigned))
					{
						continue;
					}

					if (assigned)
					{
						const bool asError = tree.mErrorUnusedButSetVariable;
						tree.m_diagnostics.push_back({tree.Tokens()[m_sig[name]].offset,
								"variable '" + std::string(Text(name)) + "' set but not used [" +
								(asError ? "-Werror=unused-but-set-variable=" :
								"-Wunused-but-set-variable=") + "]",
								asError ? GrammarDiagnosticSeverity::Error :
								GrammarDiagnosticSeverity::Warning, "syntax/unused-but-set-variable"});
					}
					else
					{
						const bool asError = tree.mErrorUnusedVariable;
						tree.m_diagnostics.push_back({tree.Tokens()[m_sig[name]].offset,
								"unused variable '" + std::string(Text(name)) + "' [" +
								(asError ? "-Werror=unused-variable" : "-Wunused-variable") + "]",
								asError ? GrammarDiagnosticSeverity::Error :
								GrammarDiagnosticSeverity::Warning, "syntax/unused-variable"});
					}
				}
			}

			if (tree.mWarnUnusedLabel)
			{
				for (std::size_t label = 0; label + 1 < m_sig.size(); ++label)
				{
					if (tree.Tokens()[m_sig[label]].kind != TokenKind::Identifier ||
						!Is(label + 1, ":") || Is(label + 2, ":") ||
						(label > 0 && !Is(label - 1, "{") && !Is(label - 1, "}") &&
						!Is(label - 1, ";")))
					{
						continue;
					}

					const auto name = Text(label);
					if (name == "case" || name == "default" || name == "public" ||
						name == "protected" || name == "private")
					{
						continue;
					}

					bool used = false;
					for (std::size_t use = 0; use + 1 < m_sig.size(); ++use)
					{
						if (Is(use, "goto") && Text(use + 1) == name)
						{
							used = true;
							break;
						}
					}

					if (used)
					{
						continue;
					}

					const bool asError = tree.mErrorUnusedLabel;
					tree.m_diagnostics.push_back({tree.Tokens()[m_sig[label]].offset,
							"label '" + std::string(name) + "' defined but not used [" +
							(asError ? "-Werror=unused-label" : "-Wunused-label") + "]",
							asError ? GrammarDiagnosticSeverity::Error :
							GrammarDiagnosticSeverity::Warning, "syntax/unused-label"});
				}
			}

			for (std::size_t operation = 1; operation + 1 < m_sig.size(); ++operation)
			{
				if (!Is(operation, "<<"))
				{
					continue;
				}

				auto countIndex = operation + 1;
				bool negative   = Is(countIndex, "-");
				if (negative)
				{
					++countIndex;
				}

				if (Is(countIndex, "(") && m_match[countIndex] == countIndex + 3 &&
					Is(countIndex + 1, "-"))
				{
					negative = true;
					countIndex += 2;
				}
				else if (Is(countIndex, "(") && m_match[countIndex] == countIndex + 2)
				{
					++countIndex;
				}

				if (countIndex >= m_sig.size() ||
					tree.Tokens()[m_sig[countIndex]].kind != TokenKind::Number)
				{
					continue;
				}

				const auto countText = Text(countIndex);
				long long count      = 0;
				const auto[end, error] = std::from_chars(
					countText.data(), countText.data() + countText.size(), count);
				if (negative ||(error == std::errc {} && end == countText.data() + countText.size()))
				{
					if (negative)
					{
						addOptionDiagnostic(tree.Tokens()[m_sig[operation - 1]].offset,
							"left shift count is negative", "syntax/shift-count-negative",
							tree.mWarnShiftCountNegative, tree.mErrorShiftCountNegative,
							"shift-count-negative");
					}
					else if (count >= 32)
					{
						addOptionDiagnostic(tree.Tokens()[m_sig[operation - 1]].offset,
							"left shift count >= width of type", "syntax/shift-count-overflow",
							tree.mWarnShiftCountOverflow, tree.mErrorShiftCountOverflow,
							"shift-count-overflow");
					}
				}

				if (tree.mWarnShiftNegativeValue)
				{
					const auto diagnosticCount = tree.m_diagnostics.size();
					auto operand               = operation;
					if (operand > 0 && Is(operand - 1, ")") &&
						m_match[operand - 1] != Invalid)
					{
						const auto open = m_match[operand - 1];
						if (open + 2 == operand - 1 &&
							((Is(open + 1, "-") && Text(open + 2) != "0" &&
							Text(open + 2).find_first_of("uU") == std::string_view::npos) ||
							(Text(open + 1).starts_with("-") && Text(open + 1) != "-0" &&
							Text(open + 1).find_first_of("uU") == std::string_view::npos)))
						{
							addOptionDiagnostic(tree.Tokens()[m_sig[open]].offset,
								"left shift of negative value", "syntax/shift-negative-value",
								tree.mWarnShiftNegativeValue, tree.mErrorShiftNegativeValue,
								"shift-negative-value");
						}
					}
					else if (operand > 1 && Is(operand - 2, "-") &&
						tree.Tokens()[m_sig[operand - 1]].kind == TokenKind::Number &&
						Text(operand - 1) != "0" && Text(operand - 1).find_first_of("uU") ==
						std::string_view::npos)
					{
						addOptionDiagnostic(tree.Tokens()[m_sig[operand - 2]].offset,
							"left shift of negative value", "syntax/shift-negative-value",
							tree.mWarnShiftNegativeValue, tree.mErrorShiftNegativeValue,
							"shift-negative-value");
					}
					else if (operand > 0 &&
						tree.Tokens()[m_sig[operand - 1]].kind == TokenKind::Number &&
						Text(operand - 1).starts_with("-") && Text(operand - 1) != "-0" &&
						Text(operand - 1).find_first_of("uU") == std::string_view::npos)
					{
						addOptionDiagnostic(tree.Tokens()[m_sig[operand - 1]].offset,
							"left shift of negative value", "syntax/shift-negative-value",
							tree.mWarnShiftNegativeValue, tree.mErrorShiftNegativeValue,
							"shift-negative-value");
					}

					if (tree.m_diagnostics.size() == diagnosticCount && operation > 0)
					{
						auto begin = operation - 1;
						if (Is(begin, ")") && m_match[begin] != Invalid)
						{
							begin = m_match[begin];
						}
						else if (begin > 0 && Is(begin - 1, "-"))
						{
							--begin;
						}

						const auto firstOffset = tree.Tokens()[m_sig[begin]].offset;
						const auto lastToken   = m_sig[operation - 1];
						auto expression = tree.m_source.substr(firstOffset,
							tree.Tokens()[lastToken].offset + tree.Tokens()[lastToken].length - firstOffset);
						while (!expression.empty() && (expression.back() == ' ' || expression.back() == '\t'))
						{
							expression.remove_suffix(1);
						}

						const bool parenthesizedNegative = expression.size() >= 2 &&
							expression.front() == '(' && expression.back() == ')';
						if (parenthesizedNegative)
						{
							expression.remove_prefix(1);
							expression.remove_suffix(1);
						}

						while (!expression.empty() && (expression.front() == ' ' || expression.front() == '\t'))
						{
							expression.remove_prefix(1);
						}

						if (expression.starts_with('-') && expression.size() > 1 &&
							expression[1] >= '1' && expression[1] <= '9' &&
							expression.find_first_of("uU") == std::string_view::npos)
						{
							const auto offset = parenthesizedNegative ? firstOffset :
							firstOffset +(tree.m_source[firstOffset] == '(' ? 1U : 0U);
							addOptionDiagnostic(offset, "left shift of negative value",
								"syntax/shift-negative-value", tree.mWarnShiftNegativeValue,
								tree.mErrorShiftNegativeValue, "shift-negative-value");
						}
					}
				}
			}

			struct DeclaredArray
			{
				std::string_view elementType;
				bool parameter;
			};

			std::unordered_map<std::string_view, std::string_view> pointerTypes;
			std::unordered_map<std::string_view, DeclaredArray> declaredArrays;
			static constexpr std::string_view builtinTypes[] = {
				"bool", "char", "char8_t", "char16_t", "char32_t", "double", "float", "int",
				"long", "short", "signed", "unsigned", "wchar_t"};
			for (std::size_t name = 1; name + 1 < m_sig.size(); ++name)
			{
				if (tree.Tokens()[m_sig[name]].kind != TokenKind::Identifier)
				{
					continue;
				}

				std::size_t type = name;
				while (type > 0 && Text(type - 1) != ";" && Text(type - 1) != "{" &&
					Text(type - 1) != "}" && Text(type - 1) != "(")
				{
					--type;
				}

				std::string_view typeName;
				bool hasPointer = false;
				for (auto part = type; part < name; ++part)
				{
					hasPointer = hasPointer || Is(part, "*");
					if (std::find(std::begin(builtinTypes), std::end(builtinTypes), Text(part)) !=
						std::end(builtinTypes))
					{
						typeName = Text(part);
					}
				}

				if (hasPointer && !typeName.empty())
				{
					pointerTypes[Text(name)] = typeName;
				}

				if (Is(name + 1, "[") && m_match[name + 1] != Invalid && !typeName.empty() &&
					!hasPointer)
				{
					const bool parameter       = type > 0 && Is(type - 1, "(");
					declaredArrays[Text(name)] = {typeName, parameter};
				}
			}

			if (tree.mWarnSignCompare)
			{
				struct IntegerType
				{
					std::string_view name;
					bool isUnsigned;
				};

				std::unordered_map<std::string_view, IntegerType> integerTypes;
				for (std::size_t name = 1; name + 1 < m_sig.size(); ++name)
				{
					if (tree.Tokens()[m_sig[name]].kind != TokenKind::Identifier)
					{
						continue;
					}

					auto typeBegin = name;
					while (typeBegin > 0 && !Is(typeBegin - 1, ";") && !Is(typeBegin - 1, "{") &&
						!Is(typeBegin - 1, "}") && !Is(typeBegin - 1, "(") &&
						!Is(typeBegin - 1, ","))
					{
						--typeBegin;
					}

					bool isUnsigned = false;
					bool isInteger  = false;
					bool isLong     = false;
					bool isShort    = false;
					for (auto part = typeBegin; part < name; ++part)
					{
						isUnsigned = isUnsigned || Is(part, "unsigned");
						isInteger = isInteger || Is(part, "int") || Is(part, "signed") ||
							Is(part, "unsigned");
						isLong  = isLong || Is(part, "long");
						isShort = isShort || Is(part, "short");
					}

					const bool followsDeclaration = Is(name + 1, ",") || Is(name + 1, ";") ||
						Is(name + 1, "=") || Is(name + 1, ")") || Is(name + 1, "[");
					if (!isInteger ||!followsDeclaration)
					{
						continue;
					}

					std::string_view typeName = isShort ? "short int" : isLong ? "long int" : "int";
					if (isUnsigned)
					{
						typeName = isShort ? "short unsigned int" : isLong ? "long unsigned int" :
						"unsigned int";
					}

					integerTypes[Text(name)] = {typeName, isUnsigned};
				}

				for (std::size_t comparison = 1; comparison + 1 < m_sig.size(); ++comparison)
				{
					if (!(Is(comparison, "==") || Is(comparison, "!=") || Is(comparison, "<") ||
						Is(comparison, ">") || Is(comparison, "<=") || Is(comparison, ">=")) ||
						tree.Tokens()[m_sig[comparison - 1]].kind != TokenKind::Identifier ||
						tree.Tokens()[m_sig[comparison + 1]].kind != TokenKind::Identifier)
					{
						continue;
					}

					const auto left  = integerTypes.find(Text(comparison - 1));
					const auto right = integerTypes.find(Text(comparison + 1));
					if (left == integerTypes.end() || right == integerTypes.end() ||
						left->second.isUnsigned == right->second.isUnsigned)
					{
						continue;
					}

					addOptionDiagnostic(tree.Tokens()[m_sig[comparison]].offset,
						"comparison of integer expressions of different signedness: '" +
						std::string(left->second.name) + "' and '" +
						std::string(right->second.name) + "'",
						"syntax/sign-compare", tree.mWarnSignCompare, tree.mErrorSignCompare,
						"sign-compare");
				}
			}

			if (tree.mWarnIntInBoolContext)
			{
				std::unordered_map<std::string_view, bool> unsignedIntegers;
				for (std::size_t name = 1; name + 1 < m_sig.size(); ++name)
				{
					if (tree.Tokens()[m_sig[name]].kind != TokenKind::Identifier)
					{
						continue;
					}

					auto typeBegin = name;
					while (typeBegin > 0 && !Is(typeBegin - 1, ";") && !Is(typeBegin - 1, "{") &&
						!Is(typeBegin - 1, "}") && !Is(typeBegin - 1, "(") &&
						!Is(typeBegin - 1, ","))
					{
						--typeBegin;
					}

					bool isInteger  = false;
					bool isUnsigned = false;
					for (auto part = typeBegin; part < name; ++part)
					{
						isInteger = isInteger || Is(part, "int") || Is(part, "signed") ||
							Is(part, "unsigned") || Is(part, "short") || Is(part, "long");
						isUnsigned = isUnsigned || Is(part, "unsigned");
					}

					const bool followsDeclaration = Is(name + 1, ",") || Is(name + 1, ";") ||
						Is(name + 1, "=") || Is(name + 1, ")") || Is(name + 1, "[");
					if (isInteger && followsDeclaration)
					{
						unsignedIntegers[Text(name)] = isUnsigned;
					}
				}

				const auto diagnoseBooleanContext = [&](std::size_t begin, std::size_t end)
				{
					for (auto operation = begin; operation < end; ++operation)
					{
						if (Is(operation, "*"))
						{
							addOptionDiagnostic(tree.Tokens()[m_sig[operation]].offset,
								"'*' in boolean context, suggest '&&' instead",
								"syntax/int-in-bool-context", tree.mWarnIntInBoolContext,
								tree.mErrorIntInBoolContext, "int-in-bool-context");
						}
						else if (Is(operation, "<<") && operation > begin)
						{
							const auto leftOperand = operation - 1;
							bool signedInteger     = false;
							if (tree.Tokens()[m_sig[leftOperand]].kind == TokenKind::Number)
							{
								signedInteger = Text(leftOperand).find_first_of("uU") == std::string_view::npos;
							}
							else if (tree.Tokens()[m_sig[leftOperand]].kind == TokenKind::Identifier)
							{
								const auto type = unsignedIntegers.find(Text(leftOperand));
								signedInteger   = type != unsignedIntegers.end() && !type->second;
							}

							if (signedInteger)
							{
								addOptionDiagnostic(tree.Tokens()[m_sig[operation]].offset,
									"'<<' in boolean context, did you mean '<'?",
									"syntax/int-in-bool-context", tree.mWarnIntInBoolContext,
									tree.mErrorIntInBoolContext, "int-in-bool-context");
							}
						}
						else if (Is(operation, "?") && operation + 3 < end &&
							tree.Tokens()[m_sig[operation + 1]].kind == TokenKind::Number &&
							Is(operation + 2, ":") &&
							tree.Tokens()[m_sig[operation + 3]].kind == TokenKind::Number)
						{
							auto isZero = [&](std::size_t literal)
							{
								auto value = Text(literal);
								while (!value.empty() && std::string_view("uUlL").find(value.back()) !=
									std::string_view::npos)
								{
									value.remove_suffix(1);
								}

								return value == "0";
							};
							const bool trueArm  = !isZero(operation + 1);
							const bool falseArm = !isZero(operation + 3);
							if (!((Text(operation + 1) == "1" && Text(operation + 3) == "0") ||
								(Text(operation + 1) == "0" && Text(operation + 3) == "1")))
							{
								std::string message = "'?:' using integer constants in boolean context";
								if (trueArm && falseArm)
								{
									message += ", the expression will always evaluate to 'true'";
								}

								addOptionDiagnostic(tree.Tokens()[m_sig[operation]].offset,
									std::move(message), "syntax/int-in-bool-context",
									tree.mWarnIntInBoolContext, tree.mErrorIntInBoolContext,
									"int-in-bool-context");
							}
						}
					}
				};

				for (std::size_t keyword = 0; keyword + 1 < m_sig.size(); ++keyword)
				{
					if ((Is(keyword, "if") || Is(keyword, "while")) && Is(keyword + 1, "(") &&
						m_match[keyword + 1] != Invalid)
					{
						diagnoseBooleanContext(keyword + 2, m_match[keyword + 1]);
					}
					else if (Is(keyword, "for") && Is(keyword + 1, "(") &&
						m_match[keyword + 1] != Invalid)
					{
						const auto close = m_match[keyword + 1];
						auto firstSemi   = keyword + 2;
						while (firstSemi < close && !Is(firstSemi, ";"))
						{
							if ((Is(firstSemi, "(") || Is(firstSemi, "[") || Is(firstSemi, "{")) &&
								m_match[firstSemi] != Invalid)
							{
								firstSemi = m_match[firstSemi];
							}

							++firstSemi;
						}

						if (firstSemi < close)
						{
							auto secondSemi = firstSemi + 1;
							while (secondSemi < close && !Is(secondSemi, ";"))
							{
								if ((Is(secondSemi, "(") || Is(secondSemi, "[") ||
									Is(secondSemi, "{")) && m_match[secondSemi] != Invalid)
								{
									secondSemi = m_match[secondSemi];
								}

								++secondSemi;
							}

							if (secondSemi < close)
							{
								diagnoseBooleanContext(firstSemi + 1, secondSemi);
							}
						}
					}
				}
			}

			for (std::size_t sizeOf = 0; sizeOf + 1 < m_sig.size(); ++sizeOf)
			{
				if (!Is(sizeOf, "sizeof"))
				{
					continue;
				}

				const bool parenthesized = Is(sizeOf + 1, "(") &&
					m_match[sizeOf + 1] != Invalid;
				const auto argument = parenthesized ? sizeOf + 2 : sizeOf + 1;
				const auto close    = parenthesized ? m_match[sizeOf + 1] : argument;
				if ((!parenthesized || close == argument + 1) && argument < m_sig.size() &&
					tree.Tokens()[m_sig[argument]].kind == TokenKind::Identifier)
				{
					const auto array = declaredArrays.find(Text(argument));
					if (array != declaredArrays.end() && array->second.parameter)
					{
						const bool asError = tree.mErrorSizeofArrayArgument;
						const auto option = asError ? "-Werror=sizeof-array-argument"
						: "-Wsizeof-array-argument";
						if (tree.mWarnSizeofArrayArgument)
						{
							tree.m_diagnostics.push_back({tree.Tokens()[m_sig[sizeOf]].offset,
									"sizeof on array function parameter '" + std::string(Text(argument)) +
									"' will return size of '" + std::string(array->second.elementType) +
									"*' [" + option + "]",
									asError ? GrammarDiagnosticSeverity::Error :
									GrammarDiagnosticSeverity::Warning, "syntax/sizeof-array-argument"});
						}
					}
				}

				if (!parenthesized || close + 1 >= m_sig.size() ||!Is(close + 1, "/") ||
					!Is(close + 2, "sizeof") ||!Is(close + 3, "(") ||
					m_match[close + 3] == Invalid)
				{
					continue;
				}

				const auto rightClose = m_match[close + 3];
				std::string_view arrayName;
				std::string_view divisorType;
				if (close == sizeOf + 4 && Is(sizeOf + 2, "*") &&
					tree.Tokens()[m_sig[sizeOf + 3]].kind == TokenKind::Identifier)
				{
					arrayName = Text(sizeOf + 3);
				}
				else if (close >= sizeOf + 3 &&
					tree.Tokens()[m_sig[sizeOf + 2]].kind == TokenKind::Identifier)
				{
					arrayName = Text(sizeOf + 2);
				}

				if (rightClose == close + 5 &&
					tree.Tokens()[m_sig[close + 4]].kind == TokenKind::Identifier)
				{
					divisorType = Text(close + 4);
				}
				else if (rightClose == close + 6 && Is(close + 4, "*") &&
					tree.Tokens()[m_sig[close + 5]].kind == TokenKind::Identifier)
				{
					const auto pointer = pointerTypes.find(Text(close + 5));
					if (pointer != pointerTypes.end())
					{
						divisorType = pointer->second;
					}
				}
				else if (rightClose == close + 7 && Is(close + 5, "[") &&
					tree.Tokens()[m_sig[close + 4]].kind == TokenKind::Identifier)
				{
					const auto pointer = pointerTypes.find(Text(close + 4));
					if (pointer != pointerTypes.end())
					{
						divisorType = pointer->second;
					}
				}

				const auto pointer = pointerTypes.find(arrayName);
				if (pointer != pointerTypes.end() && tree.mWarnSizeofPointerDiv)
				{
					const bool asError = tree.mErrorSizeofPointerDiv;
					const auto option  = asError ? "-Werror=sizeof-pointer-div" : "-Wsizeof-pointer-div";
					tree.m_diagnostics.push_back({tree.Tokens()[m_sig[close + 1]].offset,
							"division 'sizeof (" + std::string(pointer->second) + "*) / sizeof (" +
							std::string(pointer->second) + ")' does not compute the number of array elements [" +
							option + "]", asError ? GrammarDiagnosticSeverity::Error :
							GrammarDiagnosticSeverity::Warning, "syntax/sizeof-pointer-div"});
				}
				else if (arrayName.size() && declaredArrays.contains(arrayName) &&
					!divisorType.empty() && divisorType != declaredArrays[arrayName].elementType &&
					tree.mWarnSizeofArrayDiv)
				{
					const auto elementType = declaredArrays[arrayName].elementType;
					const bool asError     = tree.mErrorSizeofArrayDiv;
					const auto option      = asError ? "-Werror=sizeof-array-div" : "-Wsizeof-array-div";
					tree.m_diagnostics.push_back({tree.Tokens()[m_sig[close + 1]].offset,
							"division 'sizeof (" + std::string(elementType) + "[8]) / sizeof (" +
							std::string(divisorType) + ")' does not compute the number of array elements "
							"(element type is '" + std::string(elementType) + "', not '" +
							std::string(divisorType) + "') [" + option + "]",
							asError ? GrammarDiagnosticSeverity::Error : GrammarDiagnosticSeverity::Warning,
							"syntax/sizeof-array-div"});
				}
			}

			if (tree.mWarnArrayCompare && m_tree.Standard() >= CppStandard::Cpp20)
			{
				struct ArrayScope
				{
					std::size_t begin;
					std::size_t end;
				};

				std::unordered_map<std::string_view, std::vector<ArrayScope>> arrays;
				static constexpr std::string_view typeWords[] = {
					"auto", "bool", "char", "char8_t", "char16_t", "char32_t", "double", "float",
					"int", "long", "short", "signed", "unsigned", "wchar_t", "const", "volatile"
				};
				for (std::size_t name = 0; name + 1 < m_sig.size(); ++name)
				{
					if (m_tree.Tokens()[m_sig[name]].kind != TokenKind::Identifier ||
						!Is(name + 1, "[") || m_match[name + 1] == Invalid)
					{
						continue;
					}

					std::size_t typeBegin = name;
					while (typeBegin > 0 &&
						std::find(std::begin(typeWords), std::end(typeWords), Text(typeBegin - 1)) !=
						std::end(typeWords))
					{
						--typeBegin;
					}

					if (typeBegin == name ||
						(typeBegin > 0 && !Is(typeBegin - 1, ";") && !Is(typeBegin - 1, "{") &&
						!Is(typeBegin - 1, "}")))
					{
						continue;
					}

					ArrayScope scope {0, m_sig.size()};
					for (std::size_t open = 0; open < name; ++open)
					{
						if (Is(open, "{") && m_match[open] != Invalid && m_match[open] > name &&
							open >= scope.begin)
						{
							scope = {open + 1, m_match[open]};
						}
					}

					arrays[Text(name)].push_back(scope);
				}

				for (std::size_t comparison = 1; comparison + 1 < m_sig.size(); ++comparison)
				{
					if (!(Is(comparison, "==") || Is(comparison, "!=") || Is(comparison, "<") ||
						Is(comparison, ">") || Is(comparison, "<=") || Is(comparison, ">=")) ||
						m_tree.Tokens()[m_sig[comparison - 1]].kind != TokenKind::Identifier ||
						m_tree.Tokens()[m_sig[comparison + 1]].kind != TokenKind::Identifier)
					{
						continue;
					}

					const auto left  = arrays.find(Text(comparison - 1));
					const auto right = arrays.find(Text(comparison + 1));
					if (left == arrays.end() || right == arrays.end())
					{
						continue;
					}

					const auto inScope = [comparison](const ArrayScope& scope)
					{
						return scope.begin <= comparison && comparison < scope.end;
					};
					if (std::none_of(left->second.begin(), left->second.end(), inScope) ||
						std::none_of(right->second.begin(), right->second.end(), inScope))
					{
						continue;
					}

					const bool isError = tree.mErrorArrayCompare;
					const auto option  = isError ? "-Werror=array-compare" : "-Warray-compare";
					tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[comparison]].offset,
							std::string("comparison between two arrays is deprecated in C++20 [") + option + "]",
							isError ? GrammarDiagnosticSeverity::Error : GrammarDiagnosticSeverity::Warning,
							"syntax/array-compare"});
				}
			}

			if (tree.mWarnXorUsedAsPow)
			{
				const auto integerLiteralDigits = [](std::string_view literal)
				{
					while (!literal.empty() && (literal.back() == 'u' || literal.back() == 'U' ||
						literal.back() == 'l' || literal.back() == 'L'))
					{
						literal.remove_suffix(1);
					}

					return literal;
				};

				for (std::size_t operation = 1; operation + 1 < m_sig.size(); ++operation)
				{
					if (!Is(operation, "^") ||
						m_tree.Tokens()[m_sig[operation - 1]].kind != TokenKind::Number ||
						m_tree.Tokens()[m_sig[operation + 1]].kind != TokenKind::Number)
					{
						continue;
					}

					const std::string_view leftText  = integerLiteralDigits(Text(operation - 1));
					const std::string_view rightText = integerLiteralDigits(Text(operation + 1));
					if (leftText != "2" && leftText != "10")
					{
						continue;
					}

					std::uint64_t exponent = 0;
					const auto[end, error] = std::from_chars(
						rightText.data(), rightText.data() + rightText.size(), exponent);
					if (error != std::errc {} || end != rightText.data() + rightText.size() ||
						exponent > 18)
					{
						continue;
					}

					const std::uint64_t leftValue = leftText == "2" ? 2U : 10U;
					const std::uint64_t result    = leftValue ^ exponent;
					const bool isPowerOfTwo       = leftValue == 2;
					std::uint64_t suggestion      = isPowerOfTwo ? (1ULL << exponent) : 1U;
					if (!isPowerOfTwo)
					{
						for (std::uint64_t factor = 0; factor < exponent; ++factor)
						{
							suggestion *= 10U;
						}
					}

					const bool isError = tree.mErrorXorUsedAsPow;
					const auto option  = isError ? "-Werror=xor-used-as-pow" : "-Wxor-used-as-pow";
					std::string message = "result of '" + std::string(leftText) + "^" +
						std::string(rightText) + "' is " + std::to_string(result) + "; did you mean '";
					message += isPowerOfTwo ? "1 << " + std::string(rightText) :
					"1e" + std::string(rightText);
					message += "' (" + std::to_string(suggestion) + ")? [" + option + "]";
					tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[operation]].offset,
							std::move(message),
							isError ? GrammarDiagnosticSeverity::Error : GrammarDiagnosticSeverity::Warning,
							"syntax/xor-used-as-pow"});
				}
			}

			if (tree.mWarnRedundantMove)
			{
				for (std::size_t statement = 0; statement + 6 < m_sig.size(); ++statement)
				{
					if (!Is(statement, "return") ||!Is(statement + 1, "std") ||
						!Is(statement + 2, "::") ||!Is(statement + 3, "move") ||
						!Is(statement + 4, "(") || m_match[statement + 4] != statement + 6 ||
						tree.Tokens()[m_sig[statement + 5]].kind != TokenKind::Identifier)
					{
						continue;
					}

					const auto name  = Text(statement + 5);
					bool isParameter = false;
					for (std::size_t open = 0; open < statement; ++open)
					{
						if (!Is(open, "(") || m_match[open] == Invalid ||
							!Is(m_match[open] + 1, "{") || m_match[m_match[open] + 1] == Invalid ||
							m_match[m_match[open] + 1] < statement)
						{
							continue;
						}

						for (auto parameter = open + 1; parameter < m_match[open]; ++parameter)
						{
							if (tree.Tokens()[m_sig[parameter]].kind == TokenKind::Identifier &&
								Text(parameter) == name)
							{
								isParameter = true;
								break;
							}
						}

						if (isParameter)
						{
							break;
						}
					}

					if (!isParameter)
					{
						continue;
					}

					const bool isError = tree.mErrorRedundantMove;
					const auto option  = isError ? "-Werror=redundant-move" : "-Wredundant-move";
					tree.m_diagnostics.push_back({tree.Tokens()[m_sig[statement + 1]].offset,
							"redundant move in return statement [" + std::string(option) + "]",
							isError ? GrammarDiagnosticSeverity::Error :
							GrammarDiagnosticSeverity::Warning, "syntax/redundant-move"});
				}
			}

			if (tree.mWarnPessimizingMove)
			{
				for (std::size_t statement = 0; statement + 5 < m_sig.size(); ++statement)
				{
					if (!Is(statement, "return") ||!Is(statement + 1, "std") ||
						!Is(statement + 2, "::") ||!Is(statement + 3, "move") ||
						!Is(statement + 4, "(") || m_match[statement + 4] == Invalid)
					{
						continue;
					}

					const std::size_t close = m_match[statement + 4];
					if (close <= statement + 5)
					{
						continue;
					}

					std::size_t body = statement;
					while (body > 0)
					{
						--body;
						if (Is(body, "{") && m_match[body] > statement)
						{
							break;
						}
					}

					bool localObject = false;
					if (close == statement + 6 &&
						m_tree.Tokens()[m_sig[statement + 5]].kind == TokenKind::Identifier)
					{
						const std::string_view name = Text(statement + 5);
						for (std::size_t declaration = body + 1; declaration + 1 < statement + 5;
							++declaration)
						{
							if (!Is(declaration + 1, name) ||
								m_tree.Tokens()[m_sig[declaration + 1]].kind != TokenKind::Identifier)
							{
								continue;
							}

							if (declaration == body + 1 || Is(declaration - 1, ";") ||
								Is(declaration - 1, "{"))
							{
								localObject = true;
							}
						}
					}

					const bool temporaryObject = close > statement + 6 &&
						m_tree.Tokens()[m_sig[statement + 5]].kind == TokenKind::Identifier &&
						(Is(statement + 6, "{") || Is(statement + 6, "("));
					if (!localObject && !temporaryObject)
					{
						continue;
					}

					const bool isError = tree.mErrorPessimizingMove;
					const auto option  = isError ? "-Werror=pessimizing-move" : "-Wpessimizing-move";
					const auto message = localObject
					? "moving a local object in a return statement prevents copy elision"
					: "moving a temporary object prevents copy elision";
					tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[statement + 1]].offset,
							std::string(message) + " [" + option + "]",
							isError ? GrammarDiagnosticSeverity::Error : GrammarDiagnosticSeverity::Warning,
							"syntax/pessimizing-move"});
				}
			}

			if (tree.mWarnBoolOperation)
			{
				std::unordered_map<std::string_view, bool> boolNames;
				for (std::size_t type = 0; type + 1 < m_sig.size(); ++type)
				{
					if (Is(type, "bool") &&
						m_tree.Tokens()[m_sig[type + 1]].kind == TokenKind::Identifier)
					{
						boolNames[Text(type + 1)] = true;
					}
				}

				for (std::size_t operation = 0; operation + 1 < m_sig.size(); ++operation)
				{
					if (!Is(operation, "~"))
					{
						continue;
					}

					const std::string_view operand = Text(operation + 1);
					if (operand != "true" && operand != "false" &&
						(boolNames.find(operand) == boolNames.end()))
					{
						continue;
					}

					const bool isError = tree.mErrorBoolOperation;
					const auto option  = isError ? "-Werror=bool-operation" : "-Wbool-operation";
					tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[operation]].offset,
							std::string("'~' on an expression of type 'bool' [") + option + "]",
							isError ? GrammarDiagnosticSeverity::Error : GrammarDiagnosticSeverity::Warning,
							"syntax/bool-operation"});
				}
			}

			if (
				tree.mWarnMemsetTransposedArgs || tree.mWarnMemsetEltSize ||
				tree.mWarnSizeofPointerMemaccess)
			{
				struct ArrayShape
				{
					std::string count;
					bool elementSizeExceedsOneByte = false;
				};

				std::unordered_map<std::string_view, ArrayShape> arrays;
				static constexpr std::string_view typeWords[] = {
					"bool", "char", "char8_t", "char16_t", "char32_t", "double", "float",
					"int", "long", "short", "signed", "unsigned", "wchar_t", "const",
					"volatile"
				};
				for (std::size_t name = 1; name + 3 < m_sig.size(); ++name)
				{
					if (m_tree.Tokens()[m_sig[name]].kind != TokenKind::Identifier ||
						!Is(name + 1, "[") || m_match[name + 1] != name + 3 ||
						m_tree.Tokens()[m_sig[name + 2]].kind != TokenKind::Number)
					{
						continue;
					}

					std::size_t typeBegin = name;
					while (typeBegin > 0 && std::find(std::begin(typeWords), std::end(typeWords),
						Text(typeBegin - 1)) != std::end(typeWords))
					{
						--typeBegin;
					}

					if (typeBegin == name)
					{
						continue;
					}

					const auto count = CaseIntegerValue(name + 2, name + 3);
					if (!count || count->starts_with('-'))
					{
						continue;
					}

					bool oneByte = false;
					for (std::size_t type = typeBegin; type < name; ++type)
					{
						oneByte = oneByte || Text(type) == "bool" || Text(type) == "char" ||
							Text(type) == "char8_t";
					}

					arrays[Text(name)] = {*count, !oneByte};
				}

				std::unordered_map<std::string_view, bool> pointerNames;
				for (std::size_t star = 1; star + 1 < m_sig.size(); ++star)
				{
					if (!Is(star, "*") ||
						m_tree.Tokens()[m_sig[star + 1]].kind != TokenKind::Identifier)
					{
						continue;
					}

					const auto type = Text(star - 1);
					if (std::find(std::begin(typeWords), std::end(typeWords), type) !=
						std::end(typeWords))
					{
						pointerNames[Text(star + 1)] = true;
					}
				}

				for (std::size_t function = 0; function + 1 < m_sig.size(); ++function)
				{
					const auto functionName = Text(function);
					if ((functionName != "memset" && functionName != "__builtin_memset" &&
						functionName != "memcpy" && functionName != "__builtin_memcpy" &&
						functionName != "strncpy" && functionName != "strncat") ||
						!Is(function + 1, "(") || m_match[function + 1] == Invalid)
					{
						continue;
					}

					if (function > 0 && (Is(function - 1, ".") || Is(function - 1, "->")))
					{
						continue;
					}

					if (function > 1 && Is(function - 1, "::") &&
						Text(function - 2) != "std")
					{
						continue;
					}

					const auto close        = m_match[function + 1];
					std::size_t firstComma  = Invalid;
					std::size_t secondComma = Invalid;
					for (std::size_t argument = function + 2; argument < close; ++argument)
					{
						if ((Is(argument, "(") || Is(argument, "[") || Is(argument, "{")) &&
							m_match[argument] != Invalid)
						{
							argument = m_match[argument];
							continue;
						}

						if (!Is(argument, ","))
						{
							continue;
						}

						if (firstComma == Invalid)
						{
							firstComma = argument;
						}
						else
						{
							secondComma = argument;
							break;
						}
					}

					if (firstComma == Invalid || secondComma == Invalid)
					{
						continue;
					}

					if (tree.mWarnSizeofPointerMemaccess &&
						Is(secondComma + 1, "sizeof") && Is(secondComma + 2, "(") &&
						m_match[secondComma + 2] == close - 1)
					{
						const auto destinationBegin = function + 2;
						const auto destinationCount = firstComma - destinationBegin;
						const auto operandBegin     = secondComma + 3;
						const auto operandEnd       = close - 1;
						bool matchesDestination     = false;
						bool destinationIsAddress   = false;

						if (destinationCount == 1 && operandBegin + 1 == operandEnd &&
							m_tree.Tokens()[m_sig[destinationBegin]].kind == TokenKind::Identifier &&
							Text(destinationBegin) == Text(operandBegin) &&
							pointerNames.contains(Text(destinationBegin)))
						{
							matchesDestination = true;
						}
						else if (destinationCount == 2 && Is(destinationBegin, "&") &&
							m_tree.Tokens()[m_sig[destinationBegin + 1]].kind == TokenKind::Identifier &&
							operandBegin + 2 == operandEnd && Is(operandBegin, "&") &&
							Text(destinationBegin + 1) == Text(operandBegin + 1))
						{
							matchesDestination   = true;
							destinationIsAddress = true;
						}

						if (matchesDestination)
						{
							const auto signature = functionName == "memset" ||
								functionName == "__builtin_memset"
							? "void* memset(void*, int, size_t)"
							: functionName == "memcpy" || functionName == "__builtin_memcpy"
							? "void* memcpy(void*, const void*, size_t)"
							: functionName == "strncpy"
							? "char* strncpy(char*, const char*, size_t)"
							: "char* strncat(char*, const char*, size_t)";
							const auto suggestion = functionName == "strncpy" || functionName == "strncat"
							? "did you mean to provide an explicit length?"
							: destinationIsAddress
							? "did you mean to remove the addressof?"
							: "did you mean to dereference it?";
							const bool isError = tree.mErrorSizeofPointerMemaccess;
							const auto option = isError ? "-Werror=sizeof-pointer-memaccess"
							: "-Wsizeof-pointer-memaccess";
							tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[secondComma + 1]].offset,
									std::string("argument to 'sizeof' in '") + signature +
									"' call is the same expression as the destination; " + suggestion +
									" [" + option + "]",
									isError ? GrammarDiagnosticSeverity::Error
									: GrammarDiagnosticSeverity::Warning,
									"syntax/sizeof-pointer-memaccess"});
						}
					}

					if (tree.mWarnMemsetTransposedArgs && secondComma + 2 == close &&
						Text(firstComma + 1) != "0" && Text(secondComma + 1) == "0")
					{
						const bool isError = tree.mErrorMemsetTransposedArgs;
						const auto option = isError ? "-Werror=memset-transposed-args"
						: "-Wmemset-transposed-args";
						tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[function]].offset,
								std::string(
								"'memset' used with constant zero length parameter; this could be due to transposed "
								"parameters [") + option + "]",
								isError ? GrammarDiagnosticSeverity::Error
								: GrammarDiagnosticSeverity::Warning,
								"syntax/memset-transposed-args"});
					}

					if (tree.mWarnMemsetEltSize && firstComma == function + 3 &&
						m_tree.Tokens()[m_sig[function + 2]].kind == TokenKind::Identifier &&
						secondComma + 2 == close)
					{
						const auto array      = arrays.find(Text(function + 2));
						const auto byteLength = CaseIntegerValue(secondComma + 1, close);
						if (array == arrays.end() ||!array->second.elementSizeExceedsOneByte ||
							!byteLength || *byteLength != array->second.count)
						{
							continue;
						}

						const bool isError = tree.mErrorMemsetEltSize;
						const auto option  = isError ? "-Werror=memset-elt-size" : "-Wmemset-elt-size";
						tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[function]].offset,
								std::string("'memset' used with length equal to number of elements without "
								"multiplication by element size [") + option + "]",
								isError ? GrammarDiagnosticSeverity::Error
								: GrammarDiagnosticSeverity::Warning,
								"syntax/memset-elt-size"});
					}
				}
			}

		}

		void Run()
		{
			if (m_tree.m_cancelled || m_stop.stop_requested())
			{
				m_tree.m_cancelled = true;
				return;
			}

			m_tree.m_nodes_soa.push_back(
				static_cast<std::uint8_t>(GrammarKind::TranslationUnit),
				0,
				static_cast<std::uint32_t>(m_tree.Tokens().size()),
				static_cast<std::uint32_t>(ParseTree::RootNode),
				1);
			ParseScope(0, m_sig.size(), ParseTree::RootNode, false);
		}

	private:
		static constexpr std::uint32_t Invalid = static_cast<std::uint32_t>(-1);

		alignas(alignof(std::max_align_t)) std::array<std::byte, kScratchBytes> m_scratch_buffer;
		std::pmr::monotonic_buffer_resource m_scratch {m_scratch_buffer.data(),
			m_scratch_buffer.size()};
		ParseTree& m_tree;
		std::stop_token m_stop;
		std::pmr::vector<std::uint32_t> m_sig {&m_scratch};

		std::pmr::vector<Tok> m_sig_tok {&m_scratch};
		std::pmr::vector<std::uint32_t> m_match {&m_scratch};
		std::uint32_t m_last_expression_node = Invalid;
		std::size_t mGrammarDepth            = 0;
		const ParseReuse* m_reuse            = nullptr;
		const TypeNameOracle* m_oracle       = nullptr;
		const MacroResolver* m_resolver      = nullptr;
		// Per definition: whether the macro only decorates (memoized for this parse).
		std::unordered_map<const MacroDef*, bool> m_decoration_shape;
		// File-level names (flags above) and their order-independent hash, seeded
		// with the oracle's fingerprint; block scopes live on a stack.
		struct BlockName
		{
			std::string_view name;
			std::uint8_t flags;
		};

		// Open-addressing table (power-of-two size, linear probing) over views into the
		// source: file-level names are looked up and added thousands of times in a header.
		struct NameSlot
		{
			std::string_view name;
			std::uint64_t hash = 0;
			std::uint8_t flags = 0;
		};

		std::vector<NameSlot> m_slots;
		std::size_t m_slot_count   = 0;
		std::uint64_t m_names_hash = 0;
		std::vector<BlockName> m_block_names;
		std::vector<std::size_t> m_block_starts;
		struct SwitchContext
		{
			std::size_t node;
			std::size_t warningOffset = 0;
			std::size_t firstDefault  = Invalid;
			std::vector<std::string> caseIntegerValues;
			std::string selectorName;
			std::vector<std::string> caseNames;
			std::size_t lastCaseBodyBegin = Invalid;
			std::size_t bodyNode          = Invalid;
			std::size_t unreachableOffset = Invalid;
			bool firstCaseSeen            = false;
		};

		std::vector<SwitchContext> m_switch_contexts;
		std::size_t m_registered_upto   = 0;
		std::uint64_t m_item_names_hash = 0;
		// Top-level item currently being parsed (see FinishItem / TryReuseItem).
		bool m_item_open              = false;
		std::size_t m_item_first_sig  = 0;
		std::size_t m_item_node_begin = 0;
		std::size_t m_item_diag_begin = 0;

		std::string_view Text(std::size_t sig) const
		{
			if (sig >= m_sig.size())
				return {};
			const auto& token = m_tree.Tokens()[m_sig[sig]];
			return m_tree.m_source.substr(token.offset, token.length);
		}

		static bool Closes(Tok open, Tok close)
		{
			return (open == Tok::LParen && close == Tok::RParen) ||
				(open == Tok::LBracket && close == Tok::RBracket) ||
				(open == Tok::LBrace && close == Tok::RBrace);
		}

		std::size_t Add(GrammarKind kind, std::size_t begin, std::size_t end, std::size_t parent)
		{
			const std::size_t first = begin < m_sig.size() ? m_sig[begin] : m_tree.Tokens().size();
			const std::size_t past =
				end > begin && end - 1 < m_sig.size() ? m_sig[end - 1] + 1 : first;
			const std::uint32_t index = static_cast<std::uint32_t>(m_tree.m_nodes_soa.size());
			m_tree.m_nodes_soa.push_back(
				static_cast<std::uint8_t>(kind),
				static_cast<std::uint32_t>(first),
				static_cast<std::uint32_t>(past - first),
				static_cast<std::uint32_t>(parent),
				index + 1);
			return m_tree.m_nodes_soa.size() - 1;
		}

		// `Is(i, "template")`: the literal is resolved to a Tok at compile time, so
		// keywords and punctuators cost one byte comparison.
		bool Is(std::size_t i, TokLiteral literal) const
		{
			if (i >= m_sig_tok.size())
			{
				return false;
			}

			if (literal.tok != Tok::None)
			{
				return m_sig_tok[i] == literal.tok;
			}

			return Text(i) == literal.text;
		}

		// Runtime text (e.g. a table of operators): classify once, then compare.
		template <std::same_as<std::string_view> S>
		bool Is(std::size_t i, S text) const
		{
			if (i >= m_sig_tok.size())
			{
				return false;
			}

			const Tok tok = LookupTok(text);
			return tok != Tok::None ? m_sig_tok[i] == tok : Text(i) == text;
		}

		void SetNodeRange(std::size_t node, std::size_t begin, std::size_t end)
		{
			m_tree.m_nodes_soa.first_token[node] =
				begin < m_sig.size() ? m_sig[begin] : m_tree.Tokens().size();
			const auto past = end > begin && end - 1 < m_sig.size()
			? m_sig[end - 1] + 1
			: m_tree.m_nodes_soa.first_token[node];
			m_tree.m_nodes_soa.token_count[node] = past - m_tree.m_nodes_soa.first_token[node];
		}

		bool IsDirective(std::size_t sig) const
		{
			if (sig >= m_sig.size() ||(!Is(sig, "#") && !Is(sig, "%:")))
			{
				return false;
			}

			const auto offset = m_tree.Tokens()[m_sig[sig]].offset;

			const auto nl =
				offset == 0 ? std::string_view::npos : m_tree.m_source.rfind('\n', offset - 1);
			const auto line_start = nl == std::string_view::npos ? 0 : nl + 1;
			for (auto i = line_start; i < offset; ++i)
			{
				if (m_tree.m_source[i] != ' ' && m_tree.m_source[i] != '\t' &&
					m_tree.m_source[i] != '\r')
				{
					return false;
				}
			}

			return true;
		}

		std::size_t SkipDirective(std::size_t sig, std::size_t end, std::size_t parent)
		{
			const auto start  = sig;
			const auto offset = m_tree.Tokens()[m_sig[sig]].offset;
			auto line_end     = m_tree.m_source.find('\n', offset);
			if (line_end == std::string_view::npos)
			{
				line_end = m_tree.m_source.size();
			}
			else
			{
				++line_end;
			}

			// A directive continues over lines ending in a backslash,
			// mirroring the preprocessor span (Preprocessor::Process):
			// otherwise the continuation lines leak into the parse as code.
			while (line_end < m_tree.m_source.size())
			{
				auto body_end = line_end;
				if (m_tree.m_source[body_end - 1] == '\n')
				{
					--body_end;
				}

				if (body_end > 0 && m_tree.m_source[body_end - 1] == '\r')
				{
					--body_end;
				}

				if (body_end == 0 || m_tree.m_source[body_end - 1] != '\\')
				{
					break;
				}

				const auto next = m_tree.m_source.find('\n', line_end);
				line_end        = next == std::string_view::npos ? m_tree.m_source.size() : next + 1;
			}

			while (sig < end && m_tree.Tokens()[m_sig[sig]].offset < line_end)
			{
				++sig;
			}

			Add(GrammarKind::PreprocessorDirective, start, sig, parent);
			return sig;
		}

		std::size_t SkipGroup(std::size_t i, std::size_t end) const
		{
			if (i < end && m_match[i] != Invalid && m_match[i] > i)
			{
				return m_match[i] + 1;
			}

			return i + 1;
		}

		std::size_t FindComma(std::size_t begin, std::size_t end) const
		{
			std::size_t angle_depth = 0;
			for (auto i = begin; i < end;)
			{
				if ((Is(i, "(") || Is(i, "[") || Is(i, "{")) && m_match[i] != Invalid &&
					m_match[i] > i)
				{
					i = m_match[i] + 1;
					continue;
				}

				if (Is(i, "<") && i > begin &&
					(m_tree.Tokens()[m_sig[i - 1]].kind == TokenKind::Identifier ||
					Is(i - 1, ">") || Is(i - 1, ">>")))
				{
					++angle_depth;
				}
				else if (Is(i, ">") && angle_depth != 0)
				{
					--angle_depth;
				}
				else if (Is(i, ">>") && angle_depth != 0)
				{
					angle_depth = angle_depth > 1 ? angle_depth - kTwo : 0;
				}
				else if (Is(i, ",") && angle_depth == 0)
				{
					return i;
				}

				++i;
			}

			return end;
		}

		// A fold operator of [expr.prim.fold]: `+ - * / % ^ & | << >> += -= *=
		// /= %= ^= &= |= <<= >>= = == != < > <= >= && || , .* ->*`.
		static bool IsFoldOperator(std::string_view op)
		{
			return op == "," || op == "+" || op == "-" || op == "*" || op == "/" || op == "%" ||
				op == "^" || op == "&" || op == "|" || op == "<<" || op == ">>" || op == "&&" ||
				op == "||" || op == "==" || op == "!=" || op == "<" || op == ">" ||
				op == "<=" || op == ">=" || op == "<=>" || op == "=" || op == "+=" ||
				op == "-=" || op == "*=" || op == "/=" || op == "%=" || op == "^=" ||
				op == "&=" || op == "|=" || op == "<<=" || op == ">>=" || op == ".*" ||
				op == "->*" || op == "and" || op == "or";
		}

		// A fold-expression `(pack op ...)` / `(... op pack)` /
		// `(pack op ... op init)` holds `...` at the top level of the parentheses
		// (cppreference [expr.prim.fold]). `...` nested in brackets or template
		// arguments (a pack expansion such as `X<Ts...>`) does not count, and a
		// lone `(...)` is still an error.
		bool IsFoldExpression(std::size_t open, std::size_t close) const
		{
			bool saw_ellipsis       = false;
			bool saw_operand        = false;
			std::size_t angle_depth = 0;
			for (auto i = open + 1; i < close;)
			{
				if ((Is(i, "(") || Is(i, "[") || Is(i, "{")) && m_match[i] != Invalid &&
					m_match[i] > i)
				{
					saw_operand = true;
					i           = m_match[i] + 1;
					continue;
				}

				if (Is(i, "<") && i > open + 1 &&
					(m_tree.Tokens()[m_sig[i - 1]].kind == TokenKind::Identifier ||
					Is(i - 1, ">") || Is(i - 1, ">>")))
				{
					++angle_depth;
				}
				else if (Is(i, ">") && angle_depth != 0)
				{
					--angle_depth;
				}
				else if (Is(i, ">>") && angle_depth != 0)
				{
					angle_depth = angle_depth > 1 ? angle_depth - kTwo : 0;
				}
				else if (Is(i, "...") && angle_depth == 0)
				{
					saw_ellipsis = true;
				}
				else if (angle_depth == 0 && !IsFoldOperator(Text(i)))
				{
					saw_operand = true;
				}

				++i;
			}

			return saw_ellipsis && saw_operand;
		}

		// Parses the operand segments of a fold-expression around its top-level
		// `...` markers as children of `node`. One fold operator on each side of
		// a segment belongs to the fold itself (`(args + ...)`), so it is left
		// out; the operands stay plain expressions, which the later layers
		// already treat conservatively (Unknown/Escape) instead of crashing.
		void ParseFoldExpression(std::size_t open, std::size_t close, std::size_t node)
		{
			auto segment = open + 1;
			while (segment < close)
			{
				auto ellipsis    = segment;
				auto angle_depth = 0;
				for (; ellipsis < close;)
				{
					if ((Is(ellipsis, "(") || Is(ellipsis, "[") || Is(ellipsis, "{")) &&
						m_match[ellipsis] != Invalid && m_match[ellipsis] > ellipsis)
					{
						ellipsis = m_match[ellipsis] + 1;
						continue;
					}

					if (Is(ellipsis, "<") && ellipsis > segment &&
						(m_tree.Tokens()[m_sig[ellipsis - 1]].kind == TokenKind::Identifier ||
						Is(ellipsis - 1, ">") || Is(ellipsis - 1, ">>")))
					{
						++angle_depth;
					}
					else if (Is(ellipsis, ">") && angle_depth != 0)
					{
						--angle_depth;
					}
					else if (Is(ellipsis, ">>") && angle_depth != 0)
					{
						angle_depth = angle_depth > 1 ? angle_depth - kTwo : 0;
					}
					else if (Is(ellipsis, "...") && angle_depth == 0)
					{
						break;
					}

					++ellipsis;
				}

				auto begin = segment;
				auto end   = ellipsis;
				if (begin < end && IsFoldOperator(Text(begin)))
				{
					++begin;
				}

				if (begin < end && IsFoldOperator(Text(end - 1)))
				{
					--end;
				}

				if (begin < end)
				{
					ParseExpression(begin, end, node);
				}

				segment = ellipsis < close ? ellipsis + 1 : close;
			}
		}

		std::size_t FindTemplateClose(std::size_t open, std::size_t end) const
		{
			if (!Is(open, "<"))
			{
				return Invalid;
			}

			std::size_t depth = 1;
			for (auto i = open + 1; i < end;)
			{
				if ((Is(i, "(") || Is(i, "[") || Is(i, "{")) && m_match[i] != Invalid &&
					m_match[i] > i)
				{
					i = m_match[i] + 1;
					continue;
				}

				if (Is(i, "<"))
				{
					++depth;
				}
				else if (Is(i, ">"))
				{
					if (--depth == 0)
					{
						return i;
					}
				}
				else if (Is(i, ">>"))
				{
					if (depth <= kTwo)
					{
						return i;
					}

					depth -= kTwo;
				}
				else if ((Is(i, ";") || Is(i, "=")) && depth == 1)
				{
					return Invalid;
				}

				++i;
			}

			return Invalid;
		}

		bool IsSignificantKind(std::size_t i, TokenKind kind) const
		{
			return i < m_sig.size() && m_tree.Tokens()[m_sig[i]].kind == kind;
		}

		// `module` and `import` are contextual keywords: they begin a module-unit
		// declaration only when followed by what such a declaration continues with
		// (`module;`, `module a.b;`, `module :private;`, `import <h>;`, `import :p;`).
		// Anything else (`module = 1;`, `module::Type x;`, `import(...)`) is an ordinary name.
		bool IsModuleUnitHead(std::size_t head, std::size_t end) const
		{
			const auto next = head + 1;
			if (next >= end)
			{
				return false;
			}

			if (Is(head, "module"))
			{
				return Is(next, ";") || Is(next, ":") ||
					IsSignificantKind(next, TokenKind::Identifier);
			}

			if (Is(head, "import"))
			{
				return Is(next, ":") || Is(next, "<") ||
					IsSignificantKind(next, TokenKind::Identifier) ||
					IsSignificantKind(next, TokenKind::StringLiteral);
			}

			return false;
		}

		// `export { ... }` groups declarations; a bare `export` marks the declaration
		// that follows it. Returns the position after what was consumed; `grouped`
		// tells whether that was a whole `export { ... }` rather than the keyword alone.
		std::size_t ParseExport(
			std::size_t pos,
			std::size_t end,
			std::size_t parent,
			bool& grouped)
		{
			grouped = Is(pos + 1, "{");
			if (!grouped)
			{
				Add(GrammarKind::ExportDeclaration, pos, pos + 1, parent);
				return pos + 1;
			}

			const auto brace  = pos + 1;
			const bool closed = m_match[brace] != Invalid && m_match[brace] > brace;
			const auto close  = closed ? m_match[brace] : end;
			const auto node =
				Add(GrammarKind::ExportDeclaration, pos, closed ? close + 1 : close, parent);
			ParseScope(brace + 1, close, node, false);
			if (!closed)
			{
				m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[brace]].offset,
						"expected '}' to close export declaration"});
			}

			return closed ? close + 1 : end;
		}

		std::size_t FindSemicolon(std::size_t begin, std::size_t end) const
		{
			for (auto i = begin; i < end;)
			{
				if (Is(i, ";"))
				{
					return i;
				}

				if ((Is(i, "(") || Is(i, "[") || Is(i, "{")) && m_match[i] != Invalid &&
					m_match[i] > i)
				{
					i = m_match[i] + 1;
				}
				else
				{
					++i;
				}
			}

			return end;
		}

		std::size_t TopLevelAssignment(std::size_t begin, std::size_t end) const
		{
			for (auto i = begin; i < end;)
			{
				if (Is(i, "=") || Is(i, "{"))
				{
					return i;
				}

				if ((Is(i, "(") || Is(i, "[") || Is(i, "{")) && m_match[i] != Invalid &&
					m_match[i] > i)
				{
					i = m_match[i] + 1;
				}
				else
				{
					++i;
				}
			}

			return end;
		}

		bool IsIdentifierToken(std::size_t sig) const
		{
			return sig < m_sig.size() && m_tree.Tokens()[m_sig[sig]].kind == TokenKind::Identifier;
		}

		static bool IsBuiltinType(std::string_view text)
		{
			switch (text.size())
			{
			case kThree:
				return text == "int";
			case kFour:
				switch (text[0])
				{
				case 'v':
					return text == "void";
				case 'b':
					return text == "bool";
				case 'c':
					return text == "char";
				case 'l':
					return text == "long";
				case 'a':
					return text == "auto";
				default:
					return false;
				}
			case kFive:
				switch (text[0])
				{
				case 's':
					return text == "short";
				case 'f':
					return text == "float";
				default:
					return false;
				}
			case kSix:
				switch (text[0])
				{
				case 'd':
					return text == "double";
				case 's':
					return text == "signed";
				default:
					return false;
				}
			case kSeven:
				switch (text[0])
				{
				case 'w':
					return text == "wchar_t";
				case 'c':
					return text == "char8_t";
				default:
					return false;
				}
			case kEight:
				switch (text[0])
				{
				case 'u':
					return text == "unsigned";
				case 'c':
					return text == "char16_t" || text == "char32_t";
				case 'd':
					return text == "decltype";
				default:
					return false;
				}
			default:
				return false;
			}
		}

		static bool IsDeclSpecifierKeyword(std::string_view text)
		{
			if (IsBuiltinType(text))
			{
				return true;
			}

			switch (text.size())
			{
			case kFour:
				return text == "enum";
			case kFive:
				switch (text[0])
				{
				case 'c':
					return text == "const" || text == "class";
				case 'u':
					return text == "union";
				default:
					return false;
				}
			case kSix:
				switch (text[0])
				{
				case 's':
					return text == "static" || text == "struct";
				case 'e':
					return text == "extern";
				case 'i':
					return text == "inline";
				case 'f':
					return text == "friend";
				default:
					return false;
				}
			case kSeven:
				switch (text[0])
				{
				case 'v':
					return text == "virtual";
				case 't':
					return text == "typedef";
				case 'm':
					return text == "mutable";
				default:
					return false;
				}
			case kEight:
				switch (text[0])
				{
				case 'v':
					return text == "volatile";
				case 'e':
					return text == "explicit";
				case 't':
					return text == "typename";
				default:
					return false;
				}
			case kNine:
				switch (text[0])
				{
				case 'c':
					return text == "constexpr" || text == "consteval" ||
						text == "constinit";
				default:
					return false;
				}
			case kTwelve:
				return text == "thread_local";
			default:
				return false;
			}
		}

		static bool IsDeclarationStartKeyword(std::string_view text)
		{
			return IsDeclSpecifierKeyword(text) || text == "::" || text == "requires";
		}

		bool IsAttributeStart(std::size_t i, std::size_t end) const
		{
			return i + 1 < end && Is(i, "[") && Is(i + 1, "[");
		}

		// `alignas(expr)` / `alignas(type)` is an attribute-like specifier: it
		// may appear anywhere `[[...]]` may, so it is skipped the same way.
		bool IsAlignasStart(std::size_t i, std::size_t end) const
		{
			return i + 1 < end && Is(i, "alignas") && Is(i + 1, "(") && m_match[i + 1] != Invalid &&
				m_match[i + 1] < end;
		}

		std::size_t SkipAttributes(std::size_t i, std::size_t end, std::size_t parent)
		{
			while (IsAttributeStart(i, end) || IsAlignasStart(i, end))
			{
				const bool alignas_spec = Is(i, "alignas");
				const auto outer_close  = alignas_spec ? m_match[i + 1] : m_match[i];
				if (outer_close == Invalid || outer_close >= end)
				{
					break;
				}

				Add(GrammarKind::AttributeSpecifier, i, outer_close + 1, parent);
				i = outer_close + 1;
			}

			return i;
		}

		bool IsRequiresExpressionAt(std::size_t pos, std::size_t end) const
		{
			if (!Is(pos, "requires") || pos >= end)
			{
				return false;
			}

			auto next = pos + 1;
			if (next < end && Is(next, "(") && m_match[next] != Invalid && m_match[next] < end)
			{
				const auto after = m_match[next] + 1;
				if (after < end && Is(after, "{"))
				{
					return true;
				}

				if (after == end)
				{
					return true;
				}

				return false;
			}

			if (next < end && Is(next, "{"))
			{
				return true;
			}

			return false;
		}

		std::size_t FindTopLevelRequires(std::size_t begin, std::size_t end) const
		{
			std::unordered_map<std::size_t, std::size_t> close_cache;
			auto template_close = [&](std::size_t open)->std::size_t
			{
				if (const auto hit = close_cache.find(open); hit != close_cache.end())
				{
					return hit->second;
				}

				const std::size_t close = FindTemplateClose(open, end);
				close_cache.emplace(open, close);
				return close;
			};
			std::size_t angle_depth = 0;
			for (auto i = begin; i < end;)
			{
				if ((Is(i, "(") || Is(i, "[") || Is(i, "{")) && m_match[i] != Invalid &&
					m_match[i] > i)
				{
					i = m_match[i] + 1;
					continue;
				}

				if (Is(i, "<") && i > begin &&
					(IsIdentifierToken(i - 1) || Is(i - 1, ">") || Is(i - 1, ">>")))
				{
					const auto close = template_close(i);
					if (close != Invalid)
					{
						++angle_depth;
						++i;
						continue;
					}
				}

				if (Is(i, ">") && angle_depth != 0)
				{
					--angle_depth;
					++i;
					continue;
				}

				if (Is(i, ">>") && angle_depth != 0)
				{
					angle_depth = angle_depth > 1 ? angle_depth - kTwo : 0;
					++i;
					continue;
				}

				if (angle_depth == 0 && Is(i, "requires") && !IsRequiresExpressionAt(i, end))
				{
					return i;
				}

				++i;
			}

			return Invalid;
		}

		// Parse `::`? (identifier [<...>] `::`)* and return position of unqualified-id.
		// Emits NestedNameSpecifier nodes for each `prefix ::` segment.
		std::size_t ParseNestedNamePrefix(std::size_t begin, std::size_t end, std::size_t parent)
		{
			auto i = begin;
			if (i < end && Is(i, "::"))
			{
				++i;
			}

			while (i < end)
			{
				auto head = i;
				if (Is(head, "template"))
				{
					++head;
				}

				if (head >= end ||!IsIdentifierToken(head))
				{
					break;
				}

				auto after_name = head + 1;
				if (after_name < end && Is(after_name, "<"))
				{
					const auto close = FindTemplateClose(after_name, end);
					if (close == Invalid)
					{
						break;
					}

					after_name = close + 1;
				}

				if (after_name + 1 < end && Is(after_name, ":") && Is(after_name + 1, ":"))
				{
					break;
				}

				if (after_name < end && Is(after_name, "::"))
				{
					Add(GrammarKind::NestedNameSpecifier, i, after_name + 1, parent);
					i = after_name + 1;
					continue;
				}

				break;
			}

			return i;
		}

		std::size_t ParseQualifiedName(
			std::size_t begin,
			std::size_t end,
			std::size_t parent,
			std::size_t& name_pos)
		{
			name_pos = Invalid;
			auto i   = ParseNestedNamePrefix(begin, end, parent);
			if (i < end && Is(i, "::"))
			{
				++i;
			}

			if (i < end && Is(i, "template"))
			{
				++i;
			}

			if (i < end && Is(i, "~"))
			{
				if (i + 1 < end && IsIdentifierToken(i + 1))
				{
					name_pos = i + 1;
					return i + kTwo;
				}

				return i + 1;
			}

			if (i < end && Is(i, "operator"))
			{
				auto op = i + 1;
				if (op < end && Is(op, "(") && m_match[op] != Invalid)
				{
					op = m_match[op] + 1;
				}
				else if (op < end && Is(op, "[") && m_match[op] != Invalid)
				{
					op = m_match[op] + 1;
				}
				else if (op < end && m_tree.Tokens()[m_sig[op]].kind == TokenKind::StringLiteral &&
					Text(op) == "\"\"")
				{
					++op;
					if (op < end && IsIdentifierToken(op))
					{
						++op;
					}
				}
				else
				{
					const auto conversionEnd = ReflectionTypeEnd(op, end);
					op                       = conversionEnd > op ? conversionEnd : op + 1;
				}

				if (op < end && Is(op, "<"))
				{
					const auto close = FindTemplateClose(op, end);
					if (close != Invalid)
					{
						op = close + 1;
					}
				}

				name_pos = i;
				return op <= end ? op : end;
			}

			if (i < end && IsIdentifierToken(i))
			{
				name_pos   = i;
				auto after = i + 1;
				if (after < end && Is(after, "<"))
				{
					const auto close = FindTemplateClose(after, end);
					if (close != Invalid)
					{
						after = close + 1;
					}
				}

				return after;
			}

			return i;
		}

		// Consume decl-specifier-seq starting at begin. Returns position after specifiers.
		// Creates one TypeSpecifier node plus NestedNameSpecifier / AttributeSpecifier children.
		void ParseDecltypeSpecifier(std::size_t begin, std::size_t end, std::size_t parent)
		{
			if (begin + kTwo >= end ||!Is(begin, "decltype") ||!Is(begin + 1, "(") ||
				m_match[begin + 1] == Invalid || m_match[begin + 1] >= end)
			{
				return;
			}

			const auto close     = m_match[begin + 1];
			const auto specifier = Add(GrammarKind::DecltypeSpecifier, begin, close + 1, parent);
			if (!(close == begin + 3 && Is(begin + kTwo, "auto")))
			{
				ParseExpression(begin + kTwo, close, specifier);
			}
		}

		std::size_t ParseDeclSpecifiers(std::size_t begin, std::size_t end, std::size_t parent)
		{
			auto i                = SkipAttributes(begin, end, parent);
			const auto spec_start = i;
			bool saw_type         = false;
			while (i < end)
			{
				i = SkipAttributes(i, end, parent);
				if (i >= end)
				{
					break;
				}

				const auto text = Text(i);
				if (text == "operator")
				{
					break;
				}

				if (text == "decltype" && i + 1 < end && Is(i + 1, "(") &&
					m_match[i + 1] != Invalid)
				{
					ParseDecltypeSpecifier(i, end, parent);
					i        = m_match[i + 1] + 1;
					saw_type = true;
					continue;
				}

				if (text == "[" && Is(i + 1, ":") && m_match[i] != Invalid &&
					m_match[i] < end && Is(m_match[i] - 1, ":"))
				{
					const auto close  = m_match[i];
					const auto splice = Add(GrammarKind::SpliceExpression, i, close + 1, parent);
					ParseExpression(i + kTwo, close - 1, splice);
					i        = close + 1;
					saw_type = true;
					continue;
				}

				if (text == "struct" || text == "class" || text == "union" || text == "enum")
				{
					++i;
					i                 = SkipAttributes(i, end, parent);
					std::size_t dummy = Invalid;
					i                 = ParseQualifiedName(i, end, parent, dummy);
					saw_type          = true;

					// Inline definition `struct S [final] [: Base] { ... } name(args);`:
					// the body belongs to the type specifier, not to the declarator.
					auto body = i;
					if (body < end && Is(body, "final"))
					{
						++body;
					}

					if (body < end && Is(body, ":"))
					{
						while (body < end && !Is(body, "{") && !Is(body, ";"))
						{
							++body;
						}
					}

					if (body < end && Is(body, "{") && m_match[body] != Invalid &&
						m_match[body] < end)
					{
						i = m_match[body] + 1;
					}

					continue;
				}

				if (text == "typename")
				{
					++i;
					std::size_t ignoredName = Invalid;
					i                       = ParseQualifiedName(i, end, parent, ignoredName);
					saw_type                = true;
					continue;
				}

				if (IsDeclSpecifierKeyword(text))
				{
					if (text == "explicit" && i + 1 < end && Is(i + 1, "(") &&
						m_match[i + 1] != Invalid)
					{
						i = m_match[i + 1] + 1;
						continue;
					}

					// `signed long`, `unsigned long long`, `long double` etc. all stay in
					// specifiers.
					++i;
					saw_type |=
						IsBuiltinType(text) || text == "struct" || text == "class" ||
						text == "union" || text == "enum" || text == "typename" || text == "auto";
					// A user type name directly after `typename` belongs to the specifiers.
					if ((text == "typename" || text == "const" || text == "volatile") && i < end)
					{
						auto probe = ParseNestedNamePrefix(i, end, parent);
						if (probe < end && IsIdentifierToken(probe))
						{
							auto after = probe + 1;
							if (after < end && Is(after, "<"))
							{
								const auto close = FindTemplateClose(after, end);
								if (close != Invalid)
								{
									after = close + 1;
								}
							}

							// Only absorb it as the core type if nothing follows that looks like
							// a second declarator name (e.g. `Widget input`, not `int` alone).
							auto look = after;
							while (look < end && (Is(look, "*") || Is(look, "&") || Is(look, "&&")))
							{
								++look;
							}

							if (look < end && IsIdentifierToken(look))
							{
								i        = after;
								saw_type = true;
							}
						}
					}

					continue;
				}

				// C++23 explicit object parameter: `this Self& self`, `this auto&& self`.
				if (text == "this" && i == spec_start && i + 1 < end &&
					(IsIdentifierToken(i + 1) || Is(i + 1, "::") ||
					IsDeclSpecifierKeyword(Text(i + 1))))
				{
					++i;
					continue;
				}

				// User-defined type: nested-name-specifier? identifier [<...>] (but not the
				// declarator name). Only absorb a type when none has been seen yet; otherwise the
				// identifier is the declarator name (e.g. `left` in `int left`).
				if ((IsIdentifierToken(i) || Is(i, "::")) && !saw_type)
				{
					const auto save   = i;
					std::size_t dummy = Invalid;
					const auto after  = ParseQualifiedName(i, end, parent, dummy);
					if (after == save)
					{
						break;
					}

					// If what follows looks like a declarator name/operator, this was the type.
					auto look = after;
					while (look < end && (Is(look, "*") || Is(look, "&") || Is(look, "&&")))
					{
						++look;
					}

					// A name immediately followed by its parameter list is a
					// constructor declarator, not a user-defined return type.
					// A parenthesized pointer/reference declarator still needs
					// the preceding name as its type: `Widget (*factory)(int)`.
					const bool grouped_declarator =
						Is(look, "(") && look + 1 < end &&
						(Is(look + 1, "*") || Is(look + 1, "&") || Is(look + 1, "&&") ||
						Is(look + 1, "("));
					if (look < end && (IsIdentifierToken(look) || grouped_declarator ||
						Is(look, "~") || Is(look, "operator") || Is(look, "::")))
					{
						i        = after;
						saw_type = true;
						// A constraint followed by its placeholder (`Hashable auto`,
						// `C decltype(auto)`): `auto`/`decltype` are specifiers, not
						// the declarator name. Keep scanning so their own branches
						// absorb them instead of stranding the real name.
						if (Is(look, "auto") ||
							(Is(look, "decltype") && look + 1 < end && Is(look + 1, "(") &&
							m_match[look + 1] != Invalid))
						{
							continue;
						}

						break;
					}

					// `const A::B *` (unnamed parameter): once a cv-qualifier/specifier has
					// been consumed, a name followed only by pointer/reference operators
					// is the type; leaving it as a declarator name would strand `A::`.
					if ((spec_start < save || m_tree.NodesSoA().Kind(parent) == GrammarKind::ParameterDeclaration) &&
						(look >= end || Is(look, ",") || Is(look, "=") || Is(look, ")")))
					{
						i        = after;
						saw_type = true;
						break;
					}

					// `A f` where f is missing (e.g. end of parameter) still counts as type,
					// but a lone `name{...}` / `name[...]` is a declarator with init/suffix.
					if (after == end ||
						(after < end && (Is(after, ",") || Is(after, "=") || Is(after, ";") ||
						Is(after, ")") || Is(after, "requires"))))
					{
						i        = after;
						saw_type = true;
						break;
					}

					break;
				}

				break;
			}

			if (saw_type && spec_start < i)
			{
				Add(GrammarKind::TypeSpecifier, spec_start, i, parent);
			}

			// Qualifiers such as explicit/constexpr decorate a constructor even
			// though it has no return type. Leave its name as the declarator.
			return i;
		}

		bool LooksLikeDeclarationStart(std::size_t pos, std::size_t end) const
		{
			if (pos >= end)
			{
				return false;
			}

			const auto text = Text(pos);
			if (text == "::" || text == "template")
			{
				return true;
			}

			if (IsDeclSpecifierKeyword(text))
			{
				return true;
			}

			if (!IsIdentifierToken(pos))
			{
				return false;
			}

			auto after = pos + 1;
			if (after < end && Is(after, "<"))
			{
				const auto close = FindTemplateClose(after, end);
				if (close == Invalid)
				{
					return false;
				}

				after = close + 1;
			}

			if (after < end && Is(after, "::"))
			{
				return true;
			}

			// `Name * x`, `Name & x`, `Name x`
			auto look = after;
			while (look < end && (Is(look, "*") || Is(look, "&") || Is(look, "&&")))
			{
				++look;
			}

			if (look < end && IsIdentifierToken(look))
			{
				return true;
			}

			if (look < end && Is(look, "("))
			{
				return true;
			}

			return false;
		}

		// Extent of one constraint expression starting at pos (no tree mutation).
		// Mirrors the expression grammar's primary/postfix/binary structure so a
		// leading `requires Constraint decl` splits after the constraint, not inside it.
		std::size_t ConstraintPrimaryExtent(std::size_t pos, std::size_t end) const
		{
			if (pos >= end)
			{
				return pos;
			}

			if (Is(pos, "(") && m_match[pos] != Invalid && m_match[pos] < end)
			{
				return m_match[pos] + 1;
			}

			if (Is(pos, "[") && m_match[pos] != Invalid && m_match[pos] < end)
			{
				return m_match[pos] + 1;
			}

			if (Is(pos, "{") && m_match[pos] != Invalid && m_match[pos] < end)
			{
				return m_match[pos] + 1;
			}

			if (Is(pos, "requires"))
			{
				auto body = pos + 1;
				if (body < end && Is(body, "(") && m_match[body] != Invalid)
				{
					body = m_match[body] + 1;
				}

				while (body < end && !Is(body, "{") && !Is(body, ";"))
				{
					++body;
				}

				if (body < end && Is(body, "{") && m_match[body] != Invalid)
				{
					return m_match[body] + 1;
				}

				return body;
			}

			auto i = pos;
			if (i < end && Is(i, "::"))
			{
				++i;
			}

			if (i < end && Is(i, "template"))
			{
				++i;
			}

			if (i < end && Is(i, "~"))
			{
				if (i + 1 < end && IsIdentifierToken(i + 1))
				{
					return i + kTwo;
				}

				return i + 1;
			}

			if (i < end && Is(i, "operator"))
			{
				auto op = i + 1;
				if (op < end && (Is(op, "(") || Is(op, "[")) && m_match[op] != Invalid)
				{
					op = m_match[op] + 1;
				}
				else
				{
					++op;
				}

				return op <= end ? op : end;
			}

			if (i < end &&
				(IsIdentifierToken(i) || Is(i, "decltype") || Is(i, "sizeof") || Is(i, "alignof") ||
				Is(i, "noexcept") || Is(i, "true") || Is(i, "false") || Is(i, "nullptr") ||
				m_tree.Tokens()[m_sig[i]].kind == TokenKind::Number ||
				m_tree.Tokens()[m_sig[i]].kind == TokenKind::StringLiteral ||
				m_tree.Tokens()[m_sig[i]].kind == TokenKind::CharacterLiteral ||
				m_tree.Tokens()[m_sig[i]].kind == TokenKind::RawStringLiteral))
			{
				++i;
				if (i < end && Is(i, "<"))
				{
					const auto close = FindTemplateClose(i, end);
					// Only treat `<...>` as template args when it closes; otherwise it is a
					// relational operator terminating the constraint primary.
					if (close != Invalid)
					{
						i = close + 1;
					}
				}

				while (i + 1 < end && Is(i, "::") &&
					(IsIdentifierToken(i + 1) || Is(i + 1, "template")))
				{
					++i;
					if (Is(i, "template"))
					{
						++i;
					}

					if (i < end && IsIdentifierToken(i))
					{
						++i;
						if (i < end && Is(i, "<"))
						{
							const auto close = FindTemplateClose(i, end);
							if (close == Invalid)
							{
								break;
							}

							i = close + 1;
						}
					}
				}

				return i;
			}

			return pos;
		}

		std::size_t ConstraintExtent(std::size_t pos, std::size_t end) const
		{
			auto i = ConstraintPrimaryExtent(pos, end);
			if (i == pos)
			{
				return pos;
			}

			while (i < end)
			{
				// Postfix continuation: calls, subscripts, member access, template-ids.
				if ((Is(i, "(") || Is(i, "[")) && m_match[i] != Invalid && m_match[i] < end)
				{
					i = m_match[i] + 1;
					continue;
				}

				if (Is(i, ".") || Is(i, "->") || Is(i, "::"))
				{
					++i;
					if (i < end && (IsIdentifierToken(i) || Is(i, "template")))
					{
						++i;
					}

					continue;
				}

				if ((Is(i, "++") || Is(i, "--")) && i > pos)
				{
					++i;
					continue;
				}

				if (Is(i, "<") && i > pos &&
					(IsIdentifierToken(i - 1) || Is(i - 1, ">") || Is(i - 1, ">>")))
				{
					const auto close = FindTemplateClose(i, end);
					if (close != Invalid && close + 1 < end &&
						(Is(close + 1, "(") || Is(close + 1, "{") || Is(close + 1, "::") ||
						Is(close + 1, ",") || Is(close + 1, ">") || Is(close + 1, ">>") ||
						IsIdentifierToken(close + 1)))
					{
						i = close + 1;
						continue;
					}
				}

				// Ternary.
				if (Is(i, "?"))
				{
					++i;
					const auto mid = ConstraintExtent(i, end);
					i              = mid;
					if (i < end && Is(i, ":"))
					{
						++i;
					}

					const auto rhs = ConstraintExtent(i, end);
					i              = rhs;
					continue;
				}

				static constexpr std::string_view binary_ops[] = {
					"||", "&&", "|", "^", "&", "==", "!=", "<=", ">=", "<=>",
					"<<", ">>", "<", ">", "+", "-", "*", "/", "%", "and", "or"
				};
				bool is_binary = false;
				for (const auto op : binary_ops)
				{
					if (!Is(i, op))
					{
						continue;
					}

					if ((op == "*" || op == "&") && i + 1 < end && IsIdentifierToken(i + 1))
					{
						// `*` / `&` followed by a name at top level more likely starts a
						// declarator (`void use`) than continues the constraint.
						// Only treat as binary when the left side cannot end a constraint
						// primary... handled below by requiring a valid right-hand primary.
					}

					const auto rhs = ConstraintPrimaryExtent(i + 1, end);
					if (rhs == i + 1)
					{
						is_binary = false;
						break;
					}

					// For `*`/`&`, demand that the right side continues as an expression
					// (operator, `(`, `,`, `;`, end) rather than a lone declarator name
					// followed by `(` params or `;`.
					if ((op == "*" || op == "&") && rhs < end && IsIdentifierToken(rhs - 1))
					{
						auto look = rhs;
						while (look < end && (Is(look, "*") || Is(look, "&") || Is(look, "&&")))
						{
							++look;
						}

						if (look < end &&
							(Is(look, "(") || Is(look, ";") || Is(look, ",") || Is(look, "=")))
						{
							// Ambiguous pointer-vs-binary: prefer declaration split unless the
							// `(`/`;` clearly belongs to the constraint (e.g. call args).
							// Calls were already consumed as postfix groups above, so stop here.
							is_binary = false;
							break;
						}
					}

					i         = rhs;
					is_binary = true;
					break;
				}

				if (is_binary)
				{
					// Allow chained postfix on the right-hand side result.
					continue;
				}

				break;
			}

			return i;
		}

		// For `requires Constraint decl`, find where the constraint ends and the declaration
		// begins. Parses the constraint extent without mutating the tree, then verifies the
		// remainder looks like a declaration.
		std::size_t FindLeadingRequiresSplit(std::size_t req, std::size_t end) const
		{
			if (req == Invalid || req >= end)
			{
				return Invalid;
			}

			const auto extent = ConstraintExtent(req + 1, end);
			if (extent > req + 1 && extent < end && LooksLikeDeclarationStart(extent, end))
			{
				return extent;
			}

			return Invalid;
		}

		std::size_t FindDeclaredName(std::size_t begin, std::size_t end) const
		{
			std::size_t candidate = Invalid;
			for (auto i = begin; i < end;)
			{
				if (Is(i, "<") && i > begin && IsIdentifierToken(i - 1))
				{
					const auto close = FindTemplateClose(i, end);
					if (close != Invalid)
					{
						i = close + 1;
						continue;
					}
				}

				if (Is(i, "(") && m_match[i] != Invalid && m_match[i] > i)
				{
					bool pointer_group = false;
					for (auto j = i + 1; j < m_match[i]; ++j)
					{
						pointer_group |= Is(j, "*") || Is(j, "&") || Is(j, "&&");
					}

					if (pointer_group)
					{
						for (auto j = i + 1; j < m_match[i]; ++j)
						{
							if (IsIdentifierToken(j) && m_match[j] == Invalid)
							{
								candidate = j;
							}
						}
					}

					i = m_match[i] + 1;
					continue;
				}

				if ((Is(i, "[") || Is(i, "{")) && m_match[i] != Invalid && m_match[i] > i)
				{
					i = m_match[i] + 1;
					continue;
				}

				if (IsIdentifierToken(i))
				{
					candidate = i;
				}

				++i;
			}

			return candidate;
		}

		void ParseRequiresConstraint(std::size_t req, std::size_t clause_end, std::size_t parent)
		{
			if (req == Invalid || req + 1 >= clause_end)
			{
				return;
			}

			const auto clause = Add(GrammarKind::RequiresClause, req, clause_end, parent);
			ParseExpression(req + 1, clause_end, clause);
		}

		std::size_t FindBitfieldColon(std::size_t begin, std::size_t end) const
		{
			std::size_t angle_depth = 0;
			for (auto i = begin; i < end; ++i)
			{
				if ((Is(i, "(") || Is(i, "[") || Is(i, "{")) && m_match[i] != Invalid &&
					m_match[i] > i)
				{
					i = m_match[i];
					continue;
				}

				if (Is(i, "<") && i > begin && IsIdentifierToken(i - 1))
				{
					const auto close = FindTemplateClose(i, end);
					if (close != Invalid)
					{
						++angle_depth;
						continue;
					}
				}

				if ((Is(i, ">") || Is(i, ">>")) && angle_depth != 0)
				{
					continue;
				}

				if (Is(i, ":") && !(i + 1 < end && Is(i + 1, ":")))
				{
					return i;
				}

				if (Is(i, ";") || Is(i, ",") || Is(i, "="))
				{
					return Invalid;
				}
			}

			return Invalid;
		}

		// Parse `( params ) [cv/ref/noexcept/attrs] [-> type] [requires ...]` at pos==open.
		// Returns position after the suffix. Creates FunctionSuffix + children.
		std::size_t ParseFunctionSuffix(
			std::size_t open,
			std::size_t end,
			std::size_t declarator_node)
		{
			if (open >= end ||!Is(open, "(") || m_match[open] == Invalid)
			{
				return open;
			}

			const auto close = m_match[open];
			if (close >= end)
			{
				return open;
			}

			const auto suffix = Add(GrammarKind::FunctionSuffix, open, close + 1, declarator_node);
			auto part         = open + 1;
			if (part == close && open > 0)
			{
				// `()` empty parameter list: no ParameterDeclaration children.
			}

			while (part < close)
			{
				const auto comma    = FindComma(part, close);
				const bool ellipsis = comma == part + 1 && Is(part, "...");
				if (!ellipsis && comma > part)
				{
					// Skip `void` alone in `()` / `(void)`.
					const bool lone_void = comma == close && part + 1 == comma && Is(part, "void");
					if (!lone_void || close -(open + 1) != 1)
					{
						if (!(lone_void && part == open + 1))
						{
							const auto parameter =
								Add(GrammarKind::ParameterDeclaration, part, comma, suffix);
							const auto consumed = AddTypeAndDeclarator(part, comma, parameter);
							// A parameter that stops early while the next one clearly begins
							// means the separating comma was forgotten.
							if (consumed > part && consumed < comma &&
								LooksLikeDeclarationStart(consumed, comma))
							{
								m_tree.m_diagnostics.push_back(
									{m_tree.Tokens()[m_sig[consumed]].offset,
										std::string("expected ',' before '") +
										std::string(Text(consumed)) + "'"});
								SetNodeRange(parameter, part, consumed);
								part = consumed;
								continue;
							}
						}
					}
				}

				if (comma == close)
				{
					break;
				}

				part = comma + 1;
			}

			auto tail = close + 1;
			tail      = SkipAttributes(tail, end, suffix);
			while (tail < end && (Is(tail, "const") || Is(tail, "volatile") || Is(tail, "&") ||
				Is(tail, "&&") || Is(tail, "override") || Is(tail, "final")))
			{
				++tail;
			}

			if (tail < end && Is(tail, "noexcept"))
			{
				auto spec_end = tail + 1;
				if (spec_end < end && Is(spec_end, "(") && m_match[spec_end] != Invalid)
				{
					spec_end = m_match[spec_end] + 1;
				}

				Add(GrammarKind::NoexceptSpecifier, tail, spec_end, suffix);
				tail = spec_end;
				tail = SkipAttributes(tail, end, suffix);
			}
			else if (tail < end && Is(tail, "throw") && tail + 1 < end && Is(tail + 1, "(") &&
				m_match[tail + 1] != Invalid)
			{
				const auto spec_end = m_match[tail + 1] + 1;
				Add(GrammarKind::NoexceptSpecifier, tail, spec_end, suffix);
				tail = spec_end;
			}

			if (tail < end && Is(tail, "->"))
			{
				auto type_end = tail + 1;
				// `-> typename X<T>::type`, `-> const struct S`: specifiers before the name.
				while (type_end < end &&
					(Is(type_end, "*") || Is(type_end, "&") || Is(type_end, "&&") ||
					Is(type_end, "const") || Is(type_end, "volatile") ||
					Is(type_end, "typename") || Is(type_end, "struct") ||
					Is(type_end, "class") || Is(type_end, "union") || Is(type_end, "enum")))
				{
					++type_end;
				}

				std::size_t dummy = Invalid;
				// Reuse qualified-name scanning for the trailing type core.
				const auto name_start = type_end;
				if (Is(type_end, "decltype") && type_end + 1 < end && Is(type_end + 1, "(") &&
					m_match[type_end + 1] != Invalid && m_match[type_end + 1] < end)
				{
					type_end            = m_match[type_end + 1] + 1;
					const auto trailing = Add(GrammarKind::TrailingReturnType, tail, type_end, suffix);
					ParseDecltypeSpecifier(name_start, type_end, trailing);
					tail = type_end;
				}
				else
				{
					type_end = ParseQualifiedName(type_end, end, suffix, dummy);
					if (type_end == name_start)
					{
						++type_end;
					}

					Add(GrammarKind::TrailingReturnType, tail, type_end, suffix);
					tail = type_end;
				}
			}

			// Trailing requires-clause belongs to the suffix when present here.
			const auto req = FindTopLevelRequires(tail, end);
			if (req != Invalid)
			{
				ParseRequiresConstraint(req, end, suffix);
				SetNodeRange(suffix, open, end);
				return end;
			}

			SetNodeRange(suffix, open, tail);
			return tail;
		}

		// Parse one declarator (no top-level comma) with full pointer / core / suffix grammar.
		// Creates Declarator node with DeclaredName, PointerOperator, ArraySuffix, FunctionSuffix,
		// etc.
		std::size_t ParseSingleDeclarator(std::size_t begin, std::size_t end, std::size_t parent)
		{
			if (begin >= end)
			{
				return begin;
			}

			const auto declarator = Add(GrammarKind::Declarator, begin, end, parent);
			auto i                = SkipAttributes(begin, end, declarator);
			// Leading pointer operators: `*`, `&`, `&&` with cv-qualifiers and attributes.
			while (i < end && (Is(i, "*") || Is(i, "&") || Is(i, "&&")))
			{
				const auto start = i++;
				while (i < end && (Is(i, "const") || Is(i, "volatile")))
				{
					++i;
				}

				i = SkipAttributes(i, end, declarator);
				Add(GrammarKind::PointerOperator, start, i, declarator);
				i = SkipAttributes(i, end, declarator);
			}

			std::size_t name_pos = Invalid;
			std::size_t core_end = i;
			if (i < end && Is(i, "(") && m_match[i] != Invalid && m_match[i] < end)
			{
				// Parenthesized declarator: `(*fp)`, `(&ref)`, `(name)` for function
				// pointers/references.
				const auto inner_open  = i;
				const auto inner_close = m_match[i];
				// Emit inner pointer operators and name recursively.
				ParseSingleDeclarator(inner_open + 1, inner_close, declarator);
				core_end = inner_close + 1;
				// The outer Declarator keeps the full range; inner Declarator holds the name.
			}
			else
			{
				core_end = ParseQualifiedName(i, end, declarator, name_pos);
				if (name_pos == Invalid && core_end == i && i < end && Is(i, "[") &&
					m_match[i] != Invalid && m_match[i] < end)
				{
					// Structured binding: `auto [a, b] = ...` / `auto& [a, b] = ...`.
					// No name precedes the `[`, so this cannot be an array suffix.
					// Emit one DeclaredName per bound identifier; the Binder
					// declares a Variable for each. Bindings take no suffixes.
					const auto close = m_match[i];
					for (auto j = i + 1; j < close; ++j)
					{
						if (IsIdentifierToken(j) && m_match[j] == Invalid)
						{
							Add(GrammarKind::DeclaredName, j, j + 1, declarator);
						}
					}

					SetNodeRange(declarator, begin, close + 1);
					return close + 1;
				}

				if (name_pos == Invalid && core_end < end &&
					(Is(core_end, "*") || Is(core_end, "&") || Is(core_end, "&&")))
				{
					// Pointer-to-member `Nested::*name` / `Nested::&name`: the nested-name
					// prefix was emitted above; consume the member pointer operator here.
					const auto start = core_end++;
					while (core_end < end && (Is(core_end, "const") || Is(core_end, "volatile")))
					{
						++core_end;
					}

					core_end = SkipAttributes(core_end, end, declarator);
					Add(GrammarKind::PointerOperator, start, core_end, declarator);
					core_end = ParseQualifiedName(core_end, end, declarator, name_pos);
				}

				if (name_pos != Invalid)
				{
					Add(GrammarKind::DeclaredName, name_pos, name_pos + 1, declarator);
				}
				else if (core_end == i)
				{
					// Abstract declarator (e.g. lone `void` parameter or `...`): nothing more to
					// parse.
					SetNodeRange(declarator, begin, core_end);
					return core_end;
				}
			}

			auto tail = core_end;
			// Suffix loop: arrays, function parameter lists, trailing return, noexcept, attributes,
			// bitfield.
			while (tail < end)
			{
				tail = SkipAttributes(tail, end, declarator);
				if (tail >= end)
				{
					break;
				}

				if (Is(tail, "[") && m_match[tail] != Invalid && m_match[tail] < end)
				{
					const auto close  = m_match[tail];
					const auto suffix = Add(GrammarKind::ArraySuffix, tail, close + 1, declarator);
					if (close > tail + 1)
					{
						ParseExpression(tail + 1, close, suffix);
					}

					tail = close + 1;
					continue;
				}

				if (Is(tail, "(") && m_match[tail] != Invalid && m_match[tail] < end)
				{
					tail = ParseFunctionSuffix(tail, end, declarator);
					continue;
				}

				if (Is(tail, "->"))
				{
					auto type_end     = tail + 1;
					std::size_t dummy = Invalid;
					while (type_end < end && (Is(type_end, "typename") || Is(type_end, "struct") ||
						Is(type_end, "class") || Is(type_end, "union") ||
						Is(type_end, "enum")))
					{
						++type_end;
					}

					type_end = ParseQualifiedName(type_end, end, declarator, dummy);
					Add(GrammarKind::TrailingReturnType, tail, type_end, declarator);
					tail = type_end;
					continue;
				}

				if (Is(tail, "noexcept") ||
					(Is(tail, "throw") && tail + 1 < end && Is(tail + 1, "(")))
				{
					auto spec_end = tail + 1;
					if (spec_end < end && Is(spec_end, "(") && m_match[spec_end] != Invalid)
					{
						spec_end = m_match[spec_end] + 1;
					}

					Add(GrammarKind::NoexceptSpecifier, tail, spec_end, declarator);
					tail = spec_end;
					continue;
				}

				break;
			}

			// Bitfield `: width` (member declarations only, but harmless to recognize generally).
			const auto colon = FindBitfieldColon(tail, end);
			if (colon != Invalid && colon >= tail)
			{
				const auto suffix = Add(GrammarKind::BitfieldSuffix, colon, end, declarator);
				ParseExpression(colon + 1, end, suffix);
				tail = end;
			}

			SetNodeRange(declarator, begin, tail);
			return tail;
		}

		[[nodiscard]] bool HasKnownTypePrefix(std::size_t begin, std::size_t end) const
		{
			for (auto token = begin; token < end; ++token)
			{
				const auto& part = m_tree.Tokens()[m_sig[token]];
				if (part.kind == TokenKind::Identifier &&
					(part.tok != Tok::None || ClassOf(Text(token)) == kNameType))
				{
					return true;
				}
			}

			return false;
		}

		[[nodiscard]] bool LooksLikeDirectInitializer(std::size_t open) const
		{
			if (open == 0 ||!IsIdentifierToken(open - 1) ||
				m_tree.Tokens()[m_sig[open - 1]].tok != Tok::None)
			{
				return false;
			}

			const auto close = m_match[open];
			for (auto first = open + 1; first < close;)
			{
				const auto& token = m_tree.Tokens()[m_sig[first]];
				if (token.kind == TokenKind::Number || token.kind == TokenKind::StringLiteral ||
					token.kind == TokenKind::CharacterLiteral || token.kind == TokenKind::RawStringLiteral ||
					Is(first, "nullptr") || Is(first, "true") || Is(first, "false") ||
					(token.kind == TokenKind::Identifier&& ClassOf(Text(first)) == kNameValue))
				{
					return true;
				}

				const auto comma = FindComma(first, close);
				if (comma >= close)
				{
					break;
				}

				first = comma + 1;
			}

			return false;
		}

		std::size_t AddTypeAndDeclarator(
			std::size_t begin,
			std::size_t end,
			std::size_t parent,
			bool include_type = true)
		{
			if (begin >= end)
			{
				if (include_type)
				{
					Add(GrammarKind::TypeSpecifier, begin, end, parent);
				}

				return begin;
			}

			// Ellipsis parameter `...` has no type or name.
			if (end == begin + 1 && Is(begin, "..."))
			{
				return end;
			}

			// Trailing requires-clause: split `decl requires Constraint` at top level.
			auto declarator_end      = end;
			std::size_t trailing_req = Invalid;
			const auto req_pos       = FindTopLevelRequires(begin, end);
			if (req_pos != Invalid && !IsRequiresExpressionAt(req_pos, end))
			{
				// Distinguish initializer `= requires...` (constraint as initializer) from a
				// trailing clause: if `=` precedes requires at top level, it is an initializer.
				bool has_equals_before = false;
				for (auto k = begin; k < req_pos;)
				{
					if ((Is(k, "(") || Is(k, "[") || Is(k, "{")) && m_match[k] != Invalid &&
						m_match[k] > k)
					{
						k = m_match[k] + 1;
						continue;
					}

					if (Is(k, "="))
					{
						has_equals_before = true;
						break;
					}

					++k;
				}

				if (!has_equals_before)
				{
					trailing_req   = req_pos;
					declarator_end = req_pos;
				}
			}

			// Initializer split: top-level `=` or braced/paren init that is not a function suffix.
			auto init_pos = TopLevelAssignment(begin, declarator_end);
			// A top-level `(` group here is ambiguous between direct-initialization and a
			// function declarator suffix; ParseSingleDeclarator disambiguates via FunctionSuffix.
			// Only treat `(` as initializer when no FunctionSuffix will claim it: check whether
			// the range before `(` already contains a declarator name.
			if (init_pos >= declarator_end)
			{
				for (auto k = begin; k < declarator_end;)
				{
					if ((Is(k, "[") || Is(k, "{")) && m_match[k] != Invalid && m_match[k] > k)
					{
						k = m_match[k] + 1;
						continue;
					}

					if (Is(k, "(") && m_match[k] != Invalid && m_match[k] > k)
					{
						init_pos = k;
						break;
					}

					++k;
				}

				// If the paren group parses as a function suffix, it is not an initializer.
				if (init_pos < declarator_end && Is(init_pos, "("))
				{
					const auto maybe_name = FindDeclaredName(begin, init_pos);
					if (maybe_name != Invalid &&
						(!HasKnownTypePrefix(begin, init_pos) ||!LooksLikeDirectInitializer(init_pos)))
					{
						init_pos = declarator_end;
					}
				}
				else
				{
					init_pos = declarator_end;
				}
			}

			auto code_end = init_pos < declarator_end ? init_pos : declarator_end;
			// Bitfield width is part of the declarator, not the initializer.
			const auto colon = FindBitfieldColon(begin, code_end);
			if (colon != Invalid)
			{
				code_end = end >= colon ? code_end : code_end;
			}

			// Shared vs. per-declarator type handling: when include_type is false the caller
			// already emitted the shared TypeSpecifier; otherwise parse specifiers here.
			std::size_t spec_end = begin;
			if (include_type)
			{
				// Parse specifiers over the full declarator range so a trailing lone
				// identifier is not mistaken for a type when an initializer follows
				// (e.g. `second` in `second{right}`); clamp back to code_end.
				spec_end = ParseDeclSpecifiers(begin, declarator_end, parent);
				if (spec_end > code_end)
				{
					spec_end = code_end;
				}

				if (spec_end == begin)
				{
					// No type specifiers (e.g. constructor `Widget();`): parse bare declarator.
					spec_end = begin;
				}
			}
			else
			{
				// Skip the shared type prefix already emitted by AddDeclarationDetails.
				// Re-parse to find its extent without emitting a duplicate TypeSpecifier.
				// Temporarily parse with emission suppressed by using a scratch parent?
				// Instead compute extent via a non-emitting scan: reuse ParseDeclSpecifiers logic
				// by parsing into the InitDeclarator then removing? Simpler: find first name.
				const auto first_name = FindDeclaredName(begin, code_end);
				if (first_name != Invalid)
				{
					// Walk back over pointer operators to find declarator start.
					spec_end = first_name;
					// The shared TypeSpecifier ends before pointer operators; keep them in
					// declarator. Find where pointer run starts by scanning from begin for `*`/`&`
					// after type. Heuristic: spec_end for suffix parsing is begin of pointer run or
					// name.
					auto scan = begin;
					// Consume attributes + decl-specifier keywords + user type to locate split.
					// Reuse ParseDeclSpecifiers extent by probing with a temporary node then
					// rolling back.
					const auto nodes_before = m_tree.m_nodes_soa.size();
					const auto probe_end    = ParseDeclSpecifiers(begin, code_end, parent);
					// Remove the duplicate TypeSpecifier + children emitted by the probe.
					while (m_tree.m_nodes_soa.size() > nodes_before)
					{
						m_tree.m_nodes_soa.kind.pop_back();
						m_tree.m_nodes_soa.first_token.pop_back();
						m_tree.m_nodes_soa.token_count.pop_back();
						m_tree.m_nodes_soa.parent.pop_back();
						m_tree.m_nodes_soa.subtree_end.pop_back();
					}

					spec_end = probe_end;
					if (spec_end <= begin)
					{
						spec_end = begin;
					}

					(void) scan;
				}
				else
				{
					spec_end = begin;
				}
			}

			// Track how far parsing actually advanced so callers can detect leftovers
			// such as a declaration that lost its terminating semicolon.
			std::size_t consumed = spec_end > begin ? spec_end : begin;
			if (spec_end < code_end)
			{
				consumed = ParseSingleDeclarator(spec_end, code_end, parent);
			}
			else if (spec_end == begin && code_end > begin)
			{
				// Fallback: retain old name-only behavior so counts never regress.
				const auto name = FindDeclaredName(begin, code_end);
				if (name != Invalid)
				{
					const auto declarator = Add(GrammarKind::Declarator, name, code_end, parent);
					Add(GrammarKind::DeclaredName, name, name + 1, declarator);
					consumed = code_end;
				}
			}

			if (trailing_req != Invalid)
			{
				// `S() requires C = default;`: `= default` / `= delete` / `= 0`
				// are the function specifiers, not part of the constraint. End
				// the clause before them so the remainder parses as usual.
				auto clause_end = end;
				for (auto k = trailing_req + 1; k < end;)
				{
					if ((Is(k, "(") || Is(k, "[") || Is(k, "{")) && m_match[k] != Invalid &&
						m_match[k] > k)
					{
						k = m_match[k] + 1;
						continue;
					}

					if (Is(k, "<") && k > trailing_req + 1 && IsIdentifierToken(k - 1))
					{
						const auto close = FindTemplateClose(k, end);
						if (close != Invalid)
						{
							k = close + 1;
							continue;
						}
					}

					if (Is(k, "=") && k + 1 < end &&
						(Is(k + 1, "default") || Is(k + 1, "delete") ||
						(k + 1 < end && Text(k + 1) == "0")))
					{
						clause_end = k;
						break;
					}

					++k;
				}

				ParseRequiresConstraint(trailing_req, clause_end, parent);
				if (clause_end == end)
				{
					return end;
				}

				init_pos = clause_end;
			}

			if (init_pos < end && Is(init_pos, "="))
			{
				const auto expr_end = ParseExpression(
					init_pos + 1, declarator_end == end ? end : declarator_end, parent);
				if (expr_end > consumed)
				{
					consumed = expr_end;
				}
			}
			else if (init_pos < end && Is(init_pos, "{") && m_match[init_pos] != Invalid)
			{
				if (m_match[init_pos] + 1 > consumed)
				{
					consumed = m_match[init_pos] + 1;
				}
			}
			else if (init_pos < end && Is(init_pos, "(") && m_match[init_pos] != Invalid)
			{
				// Direct-list initialization `Type name(args)`: parse args as expressions.
				const auto close = m_match[init_pos];
				auto arg         = init_pos + 1;
				while (arg < close)
				{
					const auto next = FindComma(arg, close);
					if (arg < next)
					{
						ParseExpression(arg, next, parent);
					}

					if (next == close)
					{
						break;
					}

					arg = next + 1;
				}

				if (close + 1 > consumed)
				{
					consumed = close + 1;
				}
			}

			return consumed;
		}

		void AddDeclarationDetails(
			std::size_t begin,
			std::size_t end,
			std::size_t parent,
			bool parameter = false)
		{
			if (begin >= end)
			{
				return;
			}

			// Leading requires-clause: `requires Constraint decl` (constrained template /
			// function).
			auto body_start = begin;
			if (Is(body_start, "requires") && !IsRequiresExpressionAt(body_start, end))
			{
				const auto split = FindLeadingRequiresSplit(body_start, end);
				if (split != Invalid && split > body_start)
				{
					ParseRequiresConstraint(body_start, split, parent);
					body_start = split;
				}
			}

			// C++ declarations share one specifier sequence across comma-separated
			// declarators; keep that prefix explicit instead of duplicating it.
			const auto first_comma     = FindComma(body_start, end);
			const auto nodes_before    = m_tree.m_nodes_soa.size();
			const auto spec_end        = ParseDeclSpecifiers(body_start, first_comma, parent);
			const bool has_shared_type = spec_end > body_start;
			if (!has_shared_type)
			{
				while (m_tree.m_nodes_soa.size() > nodes_before)
				{
					m_tree.m_nodes_soa.kind.pop_back();
					m_tree.m_nodes_soa.first_token.pop_back();
					m_tree.m_nodes_soa.token_count.pop_back();
					m_tree.m_nodes_soa.parent.pop_back();
					m_tree.m_nodes_soa.subtree_end.pop_back();
				}

			}

			auto part = body_start;
			// After a missing `;` the rest is a new declaration with its own type.
			bool shares_type = has_shared_type;
			while (part < end)
			{
				const auto comma      = FindComma(part, end);
				const auto declarator = Add(GrammarKind::InitDeclarator, part, comma, parent);
				std::size_t consumed  = part;
				if (shares_type)
				{
					// Every declarator reuses the shared TypeSpecifier node above:
					// `int a, b;` declares `b`, it does not name a type `b`.
					const auto code_begin = part == body_start ? spec_end : part;
					auto init             = TopLevelAssignment(code_begin, comma);
					if (init >= comma && HasKnownTypePrefix(body_start, spec_end))
					{
						for (auto token = code_begin; token < comma; ++token)
						{
							if (Is(token, "<"))
							{
								const auto close = FindTemplateClose(token, comma);
								if (close != Invalid)
								{
									token = close;
									continue;
								}
							}

							if (m_match[token] != Invalid && m_match[token] > token)
							{
								if (Is(token, "(") && LooksLikeDirectInitializer(token))
								{
									init = token;
									break;
								}

								token = m_match[token];
							}
						}
					}

					const auto code_end = init < comma ? init : comma;
					if (code_begin < code_end)
					{
						consumed = ParseSingleDeclarator(code_begin, code_end, declarator);
					}
					else
					{
						consumed = code_end;
					}

					const auto req = FindTopLevelRequires(code_begin, comma);
					if (req != Invalid && req >= code_begin && !IsRequiresExpressionAt(req, comma))
					{
						ParseRequiresConstraint(req, comma, declarator);
						consumed = comma;
					}

					if (init < comma && Is(init, "="))
					{
						const auto expr_end = ParseExpression(init + 1, comma, declarator);
						if (expr_end > consumed)
						{
							consumed = expr_end;
						}
					}
					else if (init < comma && Is(init, "{") && m_match[init] != Invalid)
					{
						if (m_match[init] + 1 > consumed)
						{
							consumed = m_match[init] + 1;
						}
					}
					else if (init < comma && Is(init, "(") && m_match[init] != Invalid)
					{
						const auto close = m_match[init];
						for (auto argument = init + 1; argument < close;)
						{
							const auto next = FindComma(argument, close);
							if (argument < next)
							{
								ParseExpression(argument, next, declarator);
							}

							argument = next + 1;
						}

						consumed = close + 1;
					}
				}
				else
				{
					consumed = AddTypeAndDeclarator(part, comma, declarator, true);
				}

				// Parsing stopped before the `;`/`,` while a new declaration clearly
				// begins: the previous member lost its terminating semicolon. Report it
				// and re-parse the remainder as another declaration so cascading gaps
				// (two missing semicolons in a row) are all surfaced.
				if (consumed > part && consumed < comma &&
					LooksLikeDeclarationStart(consumed, comma))
				{
					m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[consumed]].offset,
							std::string("expected ';' before '") +
							std::string(Text(consumed)) + "'"});
					SetNodeRange(declarator, part, consumed);
					part        = consumed;
					shares_type = false;
					continue;
				}

				if (comma == end)
				{
					break;
				}

				part = comma + 1;
			}

			(void) parameter;
		}

		void AddFunctionParameters(std::size_t begin, std::size_t brace, std::size_t parent)
		{
			std::size_t open = Invalid;
			for (auto i = begin; i < brace; ++i)
			{
				if (Is(i, "(") && m_match[i] != Invalid && m_match[i] < brace)
				{
					open = i;
				}
			}

			if (open == Invalid)
			{
				return;
			}

			const auto close = m_match[open];
			auto part        = open + 1;
			// `()` and `(void)` carry no parameters.
			if (part == close)
			{
				return;
			}

			if (part + 1 == close && Is(part, "void"))
			{
				return;
			}

			while (part < close)
			{
				const auto comma = FindComma(part, close);
				if (comma > part && !(comma == part + 1 && Is(part, "...")))
				{
					const auto parameter =
						Add(GrammarKind::ParameterDeclaration, part, comma, parent);
					AddTypeAndDeclarator(part, comma, parameter);
				}

				if (comma == close)
				{
					break;
				}

				part = comma + 1;
			}
		}

		// Lambda `(params)`: same shape as function parameters, parented to
		// the lambda so DeclareParameter finds them. Captures, `mutable` /
		// specifiers and the trailing return type stay unparsed.
		void AddLambdaParameters(std::size_t open, std::size_t close, std::size_t parent)
		{
			auto part = open + 1;
			if (part == close)
			{
				return;
			}

			if (part + 1 == close && Is(part, "void"))
			{
				return;
			}

			while (part < close)
			{
				const auto comma    = FindComma(part, close);
				const bool ellipsis = comma == part + 1 && Is(part, "...");
				if (!ellipsis && comma > part)
				{
					const auto parameter =
						Add(GrammarKind::ParameterDeclaration, part, comma, parent);
					AddTypeAndDeclarator(part, comma, parameter);
				}

				if (comma == close)
				{
					break;
				}

				part = comma + 1;
			}
		}

		GrammarKind StatementKind(std::size_t begin, std::size_t end) const
		{
			if (begin >= end)
			{
				return GrammarKind::Error;
			}

			if (Is(begin, "return") || Is(begin, "co_return"))
			{
				return GrammarKind::ReturnStatement;
			}

			if (Is(begin, "if"))
			{
				return GrammarKind::IfStatement;
			}

			if (Is(begin, "while") || Is(begin, "for") || Is(begin, "do"))
			{
				return GrammarKind::LoopStatement;
			}

			if (Is(begin, "switch"))
			{
				return GrammarKind::SwitchStatement;
			}

			if (Is(begin, "break") || Is(begin, "continue") || Is(begin, "goto") ||
				Is(begin, "throw") || Is(begin, "co_yield"))
			{
				return GrammarKind::JumpStatement;
			}

			// `using namespace x;` / `using a::b;` / `using T = U;` inside a body:
			// same node as at namespace scope, not a declaration of a name.
			if (Is(begin, "using"))
			{
				return GrammarKind::UsingDeclaration;
			}

			// `alignas(...)` only decorates declarations.
			if (IsAlignasStart(begin, end))
			{
				return GrammarKind::DeclarationStatement;
			}

			constexpr std::string_view type_words[] = {
				"auto", "bool", "char", "char8_t", "char16_t", "char32_t",
				"double", "float", "int", "long", "short", "signed",
				"unsigned", "void", "wchar_t", "const", "constexpr", "static",
				"struct", "class", "enum", "typename", "using", "decltype"
			};
			for (const auto word : type_words)
			{
				if (Text(begin) == word)
				{
					return GrammarKind::DeclarationStatement;
				}
			}

			// A leading `::` only anchors the name at global scope (`::std::string s;`).
			const auto head = Is(begin, "::") && begin + 1 < end &&
				m_tree.Tokens()[m_sig[begin + 1]].kind == TokenKind::Identifier
			? begin + 1
			: begin;
			if (m_tree.Tokens()[m_sig[head]].kind == TokenKind::Identifier)
			{
				auto i = head + 1;
				while (i + 1 < end && Is(i, "::") &&
					m_tree.Tokens()[m_sig[i + 1]].kind == TokenKind::Identifier)
				{
					i += kTwo;
				}

				if (Is(i, "<"))
				{
					std::size_t depth = 0;
					do
					{
						if (Is(i, "<"))
						{
							++depth;
						}
						else if (Is(i, ">") && depth != 0)
						{
							--depth;
						}
						else if (Is(i, ">>") && depth != 0)
						{
							depth = depth > 1 ? depth - kTwo : 0;
						}

						++i;
					} while (i < end && depth != 0);
				}

				while (Is(i, "*") || Is(i, "&") || Is(i, "&&") || Is(i, "const"))
				{
					++i;
				}

				if (i < end && m_tree.Tokens()[m_sig[i]].kind == TokenKind::Identifier)
				{
					// `a * b;` with `a` a variable in scope is a product, whatever it looks like.
					if (!Is(head + 1, "::") && ClassOf(Text(head)) == kNameValue)
					{
						return GrammarKind::ExpressionStatement;
					}

					return GrammarKind::DeclarationStatement;
				}
			}

			return GrammarKind::ExpressionStatement;
		}

		bool HasBreakOrContinueTarget(std::size_t parent, bool isContinue) const
		{
			auto ancestor = parent;
			while (ancestor != Invalid && ancestor < m_tree.m_nodes_soa.size())
			{
				const auto kind = static_cast<GrammarKind>(m_tree.m_nodes_soa.kind[ancestor]);
				if (kind == GrammarKind::FunctionDefinition || kind == GrammarKind::LambdaExpression)
				{
					return false;
				}

				if (kind == GrammarKind::LoopStatement || kind == GrammarKind::DoStatement ||
					(!isContinue && kind == GrammarKind::SwitchStatement))
				{
					return true;
				}

				ancestor = m_tree.m_nodes_soa.parent[ancestor];
			}

			return false;
		}

		bool HasEnclosingSwitch(std::size_t parent) const
		{
			auto ancestor = parent;
			while (ancestor != Invalid && ancestor < m_tree.m_nodes_soa.size())
			{
				const auto kind = static_cast<GrammarKind>(m_tree.m_nodes_soa.kind[ancestor]);
				if (kind == GrammarKind::FunctionDefinition || kind == GrammarKind::LambdaExpression)
				{
					return false;
				}

				if (kind == GrammarKind::SwitchStatement)
				{
					return true;
				}

				ancestor = m_tree.m_nodes_soa.parent[ancestor];
			}

			return false;
		}

		std::optional<std::string> CaseIntegerValue(std::size_t begin, std::size_t end) const
		{
			bool negative = false;
			if (Is(begin, "+") || Is(begin, "-"))
			{
				negative = Is(begin, "-");
				++begin;
			}

			if (begin + 1 != end || m_tree.Tokens()[m_sig[begin]].kind != TokenKind::Number)
			{
				return std::nullopt;
			}

			std::string literal(Text(begin));
			literal.erase(std::remove(literal.begin(), literal.end(), '\''), literal.end());
			while (!literal.empty() &&
				(literal.back() == 'u' || literal.back() == 'U' || literal.back() == 'l' ||
				literal.back() == 'L' || literal.back() == 'z' || literal.back() == 'Z'))
			{
				literal.pop_back();
			}

			int base = 10;
			if (literal.starts_with("0x") || literal.starts_with("0X"))
			{
				base = 16;
				literal.erase(0, 2);
			}
			else if (literal.starts_with("0b") || literal.starts_with("0B"))
			{
				base = 2;
				literal.erase(0, 2);
			}
			else if (literal.size() > 1 && literal.front() == '0')
			{
				base = 8;
			}

			std::uint64_t value = 0;
			const auto[last, error] = std::from_chars(
				literal.data(), literal.data() + literal.size(), value, base);
			if (error != std::errc {} || last != literal.data() + literal.size())
			{
				return std::nullopt;
			}

			return negative && value != 0
			? std::optional<std::string>("-" + std::to_string(value))
			: std::optional<std::string>(std::to_string(value));
		}

		static int Precedence(std::string_view op)
		{
			if (op == ",")
			{
				return 1;
			}

			if (op == "=" || op == "+=" || op == "-=" || op == "*=" || op == "/=" || op == "%=" ||
				op == "&=" || op == "|=" || op == "^=" || op == "<<=" || op == ">>=")
			{
				return kTwo;
			}

			if (op == "?")
			{
				return kThree;
			}

			if (op == "||" || op == "or")
			{
				return kFour;
			}

			if (op == "&&" || op == "and")
			{
				return kFive;
			}

			if (op == "|")
			{
				return kSix;
			}

			if (op == "^")
			{
				return kSeven;
			}

			if (op == "&")
			{
				return kEight;
			}

			if (op == "==" || op == "!=")
			{
				return kNine;
			}

			if (op == "<" || op == ">" || op == "<=" || op == ">=" || op == "<=>")
			{
				return kTen;
			}

			if (op == "<<" || op == ">>")
			{
				return kEleven;
			}

			if (op == "+" || op == "-")
			{
				return kTwelve;
			}

			if (op == "*" || op == "/" || op == "%")
			{
				return kThirteen;
			}

			return 0;
		}

		void ReportExpectedPrimaryExpression(std::size_t position)
		{
			if (position >= m_sig.size())
			{
				m_tree.m_diagnostics.push_back(
					{m_tree.Source().size(), "expected primary-expression at end of input"});
				return;
			}

			const auto token = Text(position);
			m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[position]].offset,
					std::string("expected primary-expression before '") + std::string(token) +
					"' token"});
		}

		void ReportParenthesesWarning(std::size_t position, std::string message)
		{
			const bool warningAsError = m_tree.mErrorParentheses;
			const auto code           = warningAsError ? "-Werror=parentheses" : "-Wparentheses";
			message += " [" + std::string(code) + "]";
			m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[position]].offset,
					std::move(message), warningAsError ? GrammarDiagnosticSeverity::Error
					: GrammarDiagnosticSeverity::Warning,
					"syntax/parentheses"});
		}

		void ReportEmptyBody(std::size_t position, std::string_view statementKind)
		{
			const bool warningAsError = m_tree.mErrorEmptyBody;
			const auto option         = warningAsError ? "-Werror=empty-body" : "-Wempty-body";
			std::string message;
			if (statementKind == "do")
			{
				message = "suggest explicit braces around empty body in 'do' statement";
			}
			else
			{
				message = "suggest braces around empty body in an '" +
					std::string(statementKind) + "' statement";
			}

			message += " [" + std::string(option) + "]";
			m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[position]].offset,
					std::move(message), warningAsError ? GrammarDiagnosticSeverity::Error
					: GrammarDiagnosticSeverity::Warning,
					"syntax/empty-body"});
		}

		bool HasFallthroughComment(std::size_t begin, std::size_t end) const
		{
			for (const auto& token : m_tree.Tokens())
			{
				if ((token.kind != TokenKind::LineComment && token.kind != TokenKind::BlockComment) ||
					token.offset < begin || token.offset >= end)
				{
					continue;
				}

				auto comment = m_tree.Source().substr(token.offset, token.length);
				if (comment.starts_with("//"))
				{
					comment.remove_prefix(2);
				}
				else if (comment.starts_with("/*"))
				{
					comment.remove_prefix(2);
					if (comment.ends_with("*/"))
					{
						comment.remove_suffix(2);
					}
				}

				while (!comment.empty() && (comment.front() == ' ' || comment.front() == '\t'))
				{
					comment.remove_prefix(1);
				}

				while (!comment.empty() && (comment.back() == ' ' || comment.back() == '\t' ||
					comment.back() == '.' || comment.back() == '!'))
				{
					comment.remove_suffix(1);
				}

				for (const auto prefix :
					{
						"ELSE, ", "ELSE ", "INTENTIONAL ", "INTENTIONALLY "
				})
				{
					if (comment.starts_with(prefix))
					{
						comment.remove_prefix(std::char_traits<char>::length(prefix));
						break;
					}
				}

				std::string normalized(comment);
				for (auto& character : normalized)
				{
					if (character >= 'A' && character <= 'Z')
					{
						character = static_cast<char>(character - 'A' + 'a');
					}
				}

				static constexpr std::string_view markers[] = {
					"fallthrough", "fall through", "fall-through", "fallthru", "fall thru",
					"falls through", "falls-through", "falls-thru", "@fallthrough@",
					"-fallthrough", "lint -fallthrough"};
				if (std::find(std::begin(markers), std::end(markers), normalized) != std::end(markers))
				{
					return true;
				}
			}

			return false;
		}

		void ReportImplicitFallthrough(std::size_t statement)
		{
			const bool warningAsError = m_tree.mErrorImplicitFallthrough;
			const auto option = warningAsError ? "-Werror=implicit-fallthrough"
			: "-Wimplicit-fallthrough=";
			m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[statement]].offset,
					std::string("this statement may fall through [") + option + "]",
					warningAsError ? GrammarDiagnosticSeverity::Error
					: GrammarDiagnosticSeverity::Warning,
					"syntax/implicit-fallthrough"});
		}

		std::size_t LastDirectChild(std::size_t parent, std::size_t firstToken) const
		{
			const auto& nodes = m_tree.m_nodes_soa;
			for (auto node = nodes.size(); node > 0; --node)
			{
				const auto candidate = node - 1;
				if (nodes.Parent(candidate) == parent && nodes.FirstToken(candidate) >= firstToken)
				{
					return candidate;
				}
			}

			return Invalid;
		}

		std::size_t FirstDirectChild(std::size_t parent, std::size_t firstToken) const
		{
			const auto& nodes = m_tree.m_nodes_soa;
			for (std::size_t node = 0; node < nodes.size(); ++node)
			{
				if (nodes.Parent(node) == parent && nodes.FirstToken(node) >= firstToken)
				{
					return node;
				}
			}

			return Invalid;
		}

		bool NodeCannotFallThrough(std::size_t node) const
		{
			const auto& nodes     = m_tree.m_nodes_soa;
			const auto kind       = nodes.Kind(node);
			const auto firstToken = nodes.FirstToken(node);
			const auto firstSig = static_cast<std::size_t>(std::lower_bound(
				m_sig.begin(), m_sig.end(), firstToken) - m_sig.begin());
			if (firstSig >= m_sig.size())
			{
				return false;
			}

			if (kind == GrammarKind::ReturnStatement)
			{
				return true;
			}

			if (kind == GrammarKind::JumpStatement)
			{
				const auto keyword = Text(firstSig);
				return keyword == "break" || keyword == "continue" || keyword == "goto" ||
					keyword == "throw";
			}

			if (kind == GrammarKind::CompoundStatement)
			{
				const auto lastChild = LastDirectChild(node, firstToken + 1);
				return lastChild != Invalid && NodeCannotFallThrough(lastChild);
			}

			if (kind == GrammarKind::IfStatement)
			{
				auto conditionOpen = firstSig + 1;
				if (Is(conditionOpen, "constexpr") || Is(conditionOpen, "consteval"))
				{
					++conditionOpen;
				}
				else if (Is(conditionOpen, "!") && Is(conditionOpen + 1, "consteval"))
				{
					conditionOpen += 2;
				}

				if (!Is(conditionOpen, "(") || m_match[conditionOpen] == Invalid)
				{
					return false;
				}

				const auto bodySig = m_match[conditionOpen] + 1;
				if (bodySig >= m_sig.size())
				{
					return false;
				}

				const auto thenNode = FirstDirectChild(node, m_sig[bodySig]);
				if (thenNode == Invalid ||!NodeCannotFallThrough(thenNode))
				{
					return false;
				}

				const auto thenEnd = nodes.FirstToken(thenNode) + nodes.TokenCount(thenNode);
				const auto elseSig = static_cast<std::size_t>(std::lower_bound(
					m_sig.begin(), m_sig.end(), thenEnd) - m_sig.begin());
				if (elseSig >= m_sig.size() ||!Is(elseSig, "else") || elseSig + 1 >= m_sig.size())
				{
					return false;
				}

				const auto elseNode = FirstDirectChild(node, m_sig[elseSig + 1]);
				return elseNode != Invalid && NodeCannotFallThrough(elseNode);
			}

			return false;
		}

		void CheckImplicitFallthrough(
			std::size_t bodyBegin,
			std::size_t nextLabel,
			std::size_t parent)
		{
			if (!m_tree.mWarnImplicitFallthrough || bodyBegin >= nextLabel)
			{
				return;
			}

			const auto firstToken = m_sig[bodyBegin];
			const auto statement  = LastDirectChild(parent, firstToken);
			if (statement == Invalid || m_tree.m_nodes_soa.Kind(statement) == GrammarKind::CaseLabel ||
				NodeCannotFallThrough(statement))
			{
				return;
			}

			for (auto token = bodyBegin; token < nextLabel; ++token)
			{
				if (Text(token) == "fallthrough")
				{
					const auto offset      = m_tree.Tokens()[m_sig[token]].offset;
					const auto sourceBegin = offset > 32 ? offset - 32 : 0;
					const auto prefix      = m_tree.Source().substr(sourceBegin, offset - sourceBegin);
					if (prefix.find("[[") != std::string_view::npos ||
						prefix.find("__attribute__") != std::string_view::npos)
					{
						return;
					}
				}
			}

			const auto statementOffset = m_tree.Tokens()[firstToken].offset;
			const auto labelOffset     = m_tree.Tokens()[m_sig[nextLabel]].offset;
			if (!HasFallthroughComment(statementOffset, labelOffset))
			{
				ReportImplicitFallthrough(bodyBegin);
			}
		}

		std::size_t IndentationColumn(std::size_t offset) const
		{
			const auto source    = m_tree.Source();
			const auto lineBreak = offset == 0 ? std::string_view::npos : source.rfind('\n', offset - 1);
			const auto lineStart = lineBreak == std::string_view::npos ? 0 : lineBreak + 1;
			std::size_t column   = 0;
			for (auto position = lineStart; position < offset; ++position)
			{
				if (source[position] == ' ')
				{
					++column;
				}
				else if (source[position] == '\t')
				{
					column += 8 - column % 8;
				}
				else
				{
					return 0;
				}
			}

			return column;
		}

		bool IsOnDifferentLine(std::size_t first, std::size_t second) const
		{
			const auto source = m_tree.Source();
			return source.find('\n', first) < second;
		}

		void ReportMisleadingIndentation(std::size_t clause, std::string_view statementKind)
		{
			const bool warningAsError = m_tree.mErrorMisleadingIndentation;
			const auto option = warningAsError ? "-Werror=misleading-indentation"
			: "-Wmisleading-indentation";
			m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[clause]].offset,
					std::string("this '") + std::string(statementKind) +
					"' clause does not guard... [" + option + "]",
					warningAsError ? GrammarDiagnosticSeverity::Error
					: GrammarDiagnosticSeverity::Warning,
					"syntax/misleading-indentation"});
		}

		void CheckMisleadingIndentation(
			std::size_t clause,
			std::size_t body,
			std::size_t following,
			std::string_view statementKind)
		{
			if (!m_tree.mWarnMisleadingIndentation || body >= m_sig.size() ||
				following >= m_sig.size() || Is(body, "{") || Is(following, "else"))
			{
				return;
			}

			const auto clauseOffset    = m_tree.Tokens()[m_sig[clause]].offset;
			const auto bodyOffset      = m_tree.Tokens()[m_sig[body]].offset;
			const auto followingOffset = m_tree.Tokens()[m_sig[following]].offset;
			if (IsOnDifferentLine(clauseOffset, bodyOffset) &&
				IsOnDifferentLine(bodyOffset, followingOffset) &&
				IndentationColumn(bodyOffset) > IndentationColumn(clauseOffset) &&
				IndentationColumn(bodyOffset) == IndentationColumn(followingOffset))
			{
				ReportMisleadingIndentation(clause, statementKind);
			}
		}

		bool IsLogicalOperandBoundary(std::size_t pos, bool isAnd) const
		{
			const auto text = Text(pos);
			return text == "," || text == ";" || text == "?" || text == ":" ||
				text == "=" || text == "+=" || text == "-=" || text == "*=" ||
				text == "/=" || text == "%=" || text == "&=" || text == "|=" ||
				text == "^=" || text == "<<=" || text == ">>=" || text == "||" ||
				(isAnd && text == "&&");
		}

		bool SameLogicalOperands(std::size_t op, std::size_t begin, std::size_t end) const
		{
			const bool isAnd = Is(op, "&&");
			auto leftBegin   = op;
			while (leftBegin > begin)
			{
				const auto previous = leftBegin - 1;
				if (IsLogicalOperandBoundary(previous, isAnd))
				{
					break;
				}

				if ((Is(previous, ")") || Is(previous, "]")) && m_match[previous] != Invalid)
				{
					leftBegin = m_match[previous];
				}
				else
				{
					leftBegin = previous;
				}
			}

			auto rightEnd = op + 1;
			while (rightEnd < end)
			{
				if (IsLogicalOperandBoundary(rightEnd, isAnd))
				{
					break;
				}

				if ((Is(rightEnd, "(") || Is(rightEnd, "[")) && m_match[rightEnd] != Invalid)
				{
					rightEnd = m_match[rightEnd] + 1;
				}
				else
				{
					++rightEnd;
				}
			}

			auto leftEnd    = op;
			auto rightBegin = op + 1;
			const bool leftParenthesized = leftBegin < op && Is(leftBegin, "(") &&
				m_match[leftBegin] == op - 1;
			const bool rightParenthesized = rightBegin < rightEnd && Is(rightBegin, "(") &&
				m_match[rightBegin] == rightEnd - 1;
			if (leftParenthesized != rightParenthesized)
			{
				return false;
			}

			while (leftBegin < op && Is(leftBegin, "(") && m_match[leftBegin] == op - 1)
			{
				++leftBegin;
				--leftEnd;
			}

			while (rightBegin < rightEnd && Is(rightBegin, "(") &&
				m_match[rightBegin] == rightEnd - 1)
			{
				++rightBegin;
				--rightEnd;
			}

			const auto leftSize  = leftEnd - leftBegin;
			const auto rightSize = rightEnd - rightBegin;
			if (leftSize != rightSize)
			{
				return false;
			}

			for (std::size_t index = 0; index < leftSize; ++index)
			{
				if (Text(leftBegin + index) != Text(rightBegin + index))
				{
					return false;
				}
			}

			return leftSize > 0;
		}

		void ReportLogicalOpWarnings(std::size_t begin, std::size_t end)
		{
			for (auto pos = begin; pos < end; ++pos)
			{
				if ((Is(pos, "(") || Is(pos, "[") || Is(pos, "{")) &&
					m_match[pos] != Invalid && m_match[pos] < end)
				{
					pos = m_match[pos];
					continue;
				}

				if (!Is(pos, "&&") && !Is(pos, "||"))
				{
					continue;
				}

				if (!SameLogicalOperands(pos, begin, end))
				{
					continue;
				}

				const bool warningAsError = m_tree.mErrorLogicalOp;
				const auto operatorName   = Is(pos, "&&") ? "and" : "or";
				const auto option         = warningAsError ? "-Werror=logical-op" : "-Wlogical-op";
				m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[begin]].offset,
						std::string("logical '") + operatorName + "' of equal expressions [" + option + "]",
						warningAsError ? GrammarDiagnosticSeverity::Error
						: GrammarDiagnosticSeverity::Warning,
						"syntax/logical-op"});
			}
		}

		void ReportParenthesesWarnings(std::size_t begin, std::size_t end)
		{
			if ((!m_tree.mWarnParentheses && !m_tree.mWarnLogicalNotParentheses &&
				!m_tree.mWarnLogicalOp) ||
				begin >= end)
			{
				return;
			}

			std::vector<std::size_t> logicalAnd;
			std::vector<std::size_t> assignments;
			bool hasLogicalOr               = false;
			bool hasChainedComparison       = false;
			bool hasComparisonBitwiseMix    = false;
			std::size_t comparisonCount     = 0;
			std::size_t firstComparison     = Invalid;
			std::size_t segmentComparison   = Invalid;
			std::size_t segmentBitwise      = Invalid;
			std::size_t ambiguousComparison = Invalid;
			for (auto pos = begin; pos < end; ++pos)
			{
				if ((Is(pos, "(") || Is(pos, "[") || Is(pos, "{")) &&
					m_match[pos] != Invalid && m_match[pos] < end)
				{
					pos = m_match[pos];
					continue;
				}

				const auto text = Text(pos);
				if (text == "&&")
				{
					logicalAnd.push_back(pos);
					comparisonCount   = 0;
					segmentComparison = Invalid;
					segmentBitwise    = Invalid;
				}
				else if (text == "||")
				{
					hasLogicalOr      = true;
					comparisonCount   = 0;
					segmentComparison = Invalid;
					segmentBitwise    = Invalid;
				}
				else if (text == "<" || text == ">" || text == "<=" || text == ">=" ||
					text == "==" || text == "!=")
				{
					if (firstComparison == Invalid)
					{
						firstComparison = pos;
					}

					if (segmentBitwise != Invalid)
					{
						hasComparisonBitwiseMix = true;
						ambiguousComparison     = pos;
					}

					if (segmentComparison == Invalid)
					{
						segmentComparison = pos;
					}

					++comparisonCount;
					hasChainedComparison = hasChainedComparison || comparisonCount > 1;
				}
				else if (text == "&" || text == "|" || text == "^")
				{
					if (segmentComparison != Invalid)
					{
						hasComparisonBitwiseMix = true;
						ambiguousComparison     = segmentComparison;
					}

					if (segmentBitwise == Invalid)
					{
						segmentBitwise = pos;
					}
				}
				else if (text == "=" || text == "+=" || text == "-=" || text == "*=" ||
					text == "/=" || text == "%=" || text == "&=" || text == "|=" ||
					text == "^=" || text == "<<=" || text == ">>=")
				{
					assignments.push_back(pos);
					comparisonCount   = 0;
					segmentComparison = Invalid;
					segmentBitwise    = Invalid;
				}
				else if (text == "?" || text == ":" || text == ",")
				{
					comparisonCount   = 0;
					segmentComparison = Invalid;
					segmentBitwise    = Invalid;
				}
			}

			if (!assignments.empty())
			{
				ReportParenthesesWarning(begin,
					"suggest parentheses around assignment used as truth value");
			}

			if (hasChainedComparison)
			{
				ReportParenthesesWarning(begin,
					"comparisons like 'X<=Y<=Z' do not have their mathematical meaning");
			}

			if (hasComparisonBitwiseMix)
			{
				ReportParenthesesWarning(ambiguousComparison,
					"suggest parentheses around comparison in operand of '" +
					std::string(Text(segmentBitwise)) + "'");
			}

			if (!logicalAnd.empty() && hasLogicalOr)
			{
				ReportParenthesesWarning(logicalAnd.front(),
					"suggest parentheses around '&&' within '||'");
			}

			if (m_tree.mWarnLogicalNotParentheses && Is(begin, "!") &&
				!Is(begin + 1, "(") && firstComparison != Invalid)
			{
				const bool warningAsError = m_tree.mErrorLogicalNotParentheses;
				const auto option = warningAsError ? "-Werror=logical-not-parentheses"
				: "-Wlogical-not-parentheses";
				m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[firstComparison]].offset,
						std::string("logical not is only applied to the left hand side of comparison [") +
						option + "]",
						warningAsError ? GrammarDiagnosticSeverity::Error
						: GrammarDiagnosticSeverity::Warning,
						"syntax/logical-not-parentheses"});
			}
		}

		std::size_t ParseExpression(
			std::size_t pos,
			std::size_t end,
			std::size_t parent,
			int minimum = 1)
		{
			if (mGrammarDepth >= kMaxGrammarDepth && pos < end)
			{
				m_last_expression_node = Add(GrammarKind::ErrorExpression, pos, end, parent);
				m_tree.m_diagnostics.push_back(
					{m_tree.Tokens()[m_sig[pos]].offset, "maximum grammar nesting exceeded"});
				return end;
			}

			const DepthGuard depth(mGrammarDepth);
			if (m_stop.stop_requested())
			{
				m_tree.m_cancelled     = true;
				m_last_expression_node = Invalid;
				return end;
			}

			// A conditional-compilation line between operands (`a(0),\n#ifdef X\n b(1),`, as in a
			// constructor initializer list) is not part of the expression.
			while (pos < end && IsDirective(pos))
			{
				pos = SkipDirective(pos, end, parent);
			}

			if (pos >= end)
			{
				m_last_expression_node = Invalid;
				return pos;
			}

			const auto begin = pos;
			std::size_t root = Invalid;
			const auto first = Text(pos);
			if (first == "+" || first == "-" || first == "!" || first == "~" || first == "*" ||
				first == "&" || first == "++" || first == "--" || first == "co_await" ||
				first == "^^" ||
				(first == "::" && pos + 1 < end && (Is(pos + 1, "new") || Is(pos + 1, "delete"))))
			{
				root = Add(GrammarKind::UnaryExpression, begin, begin + 1, parent);
				++pos;
				if (first == "^^" && Is(pos, "::") &&
					(pos + 1 == end ||!IsIdentifierToken(pos + 1)))
				{
					Add(GrammarKind::IdentifierExpression, pos, pos + 1, root);
					++pos;
				}
				else if (first == "^^" && ReflectionTypeEnd(pos, end) > pos)
				{
					const auto type_begin = pos;
					pos                   = ReflectionTypeEnd(pos, end);
					Add(GrammarKind::TypeSpecifier, type_begin, pos, root);
				}
				else
				{
					if (pos >= end)
					{
						ReportExpectedPrimaryExpression(end);
					}
					else
					{
						pos = ParseExpression(pos, end, root, kFourteen);
					}
				}

				SetNodeRange(root, begin, pos);
			}
			else if (first == "(" && m_match[pos] != Invalid && m_match[pos] < end &&
				IsCastTypeId(pos + 1, m_match[pos]) &&
				StartsCastOperand(m_match[pos] + 1, end))
			{
				// `(T) operand`, with `T` known to be a type: a cast, not a group.
				const auto close = m_match[pos];
				root             = Add(GrammarKind::CastExpression, begin, close + 1, parent);
				Add(GrammarKind::TypeSpecifier, pos + 1, close, root);
				pos = ParseExpression(close + 1, end, root, kFourteen);
				SetNodeRange(root, begin, pos);
			}
			else if (first == "(" && m_match[pos] != Invalid && m_match[pos] < end)
			{
				const auto close = m_match[pos];
				const auto node  = Add(GrammarKind::ParenthesizedExpression, pos, close + 1, parent);
				if (IsFoldExpression(pos, close))
				{
					ParseFoldExpression(pos, close, node);
				}
				else
				{
					auto inner = pos + 1;
					ParseExpression(inner, close, node);
				}

				pos  = close + 1;
				root = node;
				(void) node;
			}
			else if ((first == "template" || first == "typename") && Is(pos + 1, "[") && Is(pos + kTwo, ":") &&
				m_match[pos + 1] != Invalid && m_match[pos + 1] < end &&
				Is(m_match[pos + 1] - 1, ":"))
			{
				const auto close = m_match[pos + 1];
				root             = Add(GrammarKind::SpliceExpression, pos, close + 1, parent);
				ParseExpression(pos + kThree, close - 1, root);
				pos = close + 1;
			}
			else if (first == "[" && Is(pos + 1, ":") && m_match[pos] != Invalid &&
				m_match[pos] < end && Is(m_match[pos] - 1, ":"))
			{
				const auto close = m_match[pos];
				root             = Add(GrammarKind::SpliceExpression, pos, close + 1, parent);
				ParseExpression(pos + 2, close - 1, root);
				pos = close + 1;
			}
			else if (first == "[" && m_match[pos] != Invalid && m_match[pos] < end)
			{
				const std::size_t capture_close = m_match[pos];
				std::size_t param_open          = Invalid;
				std::size_t param_close         = Invalid;
				std::size_t body                = capture_close + 1;
				if (Is(body, "("))
				{
					if (m_match[body] != Invalid && m_match[body] < end)
					{
						param_open  = body;
						param_close = m_match[body];
					}

					body = SkipGroup(body, end);
				}

				while (body < end && !Is(body, "{") && !Is(body, ";"))
				{
					++body;
				}

				if (Is(body, "{") && m_match[body] != Invalid)
				{
					const auto lambda =
						Add(GrammarKind::LambdaExpression, pos, m_match[body] + 1, parent);
					if (param_open != Invalid)
					{
						// Parameter list: declared like function parameters so
						// uses in the body resolve (and shadow correctly).
						// Captures stay unmodeled (see rename).
						AddLambdaParameters(param_open, param_close, lambda);
					}

					std::size_t body_pos = body;
					ParseCompound(body_pos, m_match[body] + 1, lambda);
					pos  = m_match[body] + 1;
					root = lambda;
				}
				else
				{
					root = Add(GrammarKind::ErrorExpression, pos, capture_close + 1, parent);
					pos  = capture_close + 1;
				}
			}
			else if (first == "requires")
			{
				auto body = pos + 1;
				if (Is(body, "(") && m_match[body] != Invalid)
				{
					body = SkipGroup(body, end);
				}

				while (body < end && !Is(body, "{") && !Is(body, ";"))
				{
					++body;
				}

				if (Is(body, "{") && m_match[body] != Invalid)
				{
					const auto close = m_match[body];
					const auto node  = Add(GrammarKind::RequiresExpression, pos, close + 1, parent);
					// Local parameters `requires (T a, U&& u)`: parse like function
					// parameters so names resolve; they have no linkage and are
					// only notation for the requirements.
					if (Is(pos + 1, "(") && m_match[pos + 1] != Invalid &&
						m_match[pos + 1] < close)
					{
						const auto open  = pos + 1;
						const auto paren = m_match[open];
						auto part        = open + 1;
						while (part < paren)
						{
							const auto comma    = FindComma(part, paren);
							const bool ellipsis = comma == part + 1 && Is(part, "...");
							if (!ellipsis && comma > part)
							{
								const auto parameter =
									Add(GrammarKind::ParameterDeclaration, part, comma, node);
								AddTypeAndDeclarator(part, comma, parameter);
							}

							if (comma == paren)
							{
								break;
							}

							part = comma + 1;
						}
					}

					auto requirement = body + 1;
					while (requirement < close)
					{
						const auto semi            = FindSemicolon(requirement, close);
						const auto requirement_end = semi < close ? semi + 1 : close;
						if (requirement_end > requirement)
						{
							const auto item =
								Add(GrammarKind::Requirement, requirement, requirement_end, node);
							if (semi < close && semi > requirement)
							{
								if (Is(requirement, "{") && m_match[requirement] != Invalid &&
									m_match[requirement] < semi)
								{
									const auto expressionClose = m_match[requirement];
									ParseExpression(requirement + 1, expressionClose, item);
									auto tail = expressionClose + 1;
									if (Is(tail, "noexcept"))
									{
										Add(GrammarKind::NoexceptSpecifier, tail, tail + 1, item);
										++tail;
									}

									if (Is(tail, "->"))
									{
										ParseExpression(tail + 1, semi, item);
									}
								}
								else
								{
									ParseExpression(requirement, semi, item);
								}
							}
						}

						requirement = requirement_end;
					}

					pos  = close + 1;
					root = node;
				}
				else
				{
					root = Add(GrammarKind::ErrorExpression, pos, body, parent);
					pos  = body;
				}
			}
			else if ((first == "sizeof" || first == "alignof") && Is(pos + 1, "(") &&
				m_match[pos + 1] != Invalid && m_match[pos + 1] < end &&
				IsCastTypeId(pos + kTwo, m_match[pos + 1]))
			{
				const auto close = m_match[pos + 1];
				root             = Add(GrammarKind::UnaryExpression, begin, close + 1, parent);
				Add(GrammarKind::TypeSpecifier, pos + kTwo, close, root);
				pos = close + 1;
			}
			else if (first == "sizeof" && Is(pos + 1, "...") && Is(pos + kTwo, "(") &&
				m_match[pos + kTwo] != Invalid && m_match[pos + kTwo] < end)
			{
				const auto close = m_match[pos + kTwo];
				root             = Add(GrammarKind::UnaryExpression, begin, close + 1, parent);
				ParseExpression(pos + kThree, close, root);
				pos = close + 1;
			}
			else if (first == "typename" && Is(pos + 1, "decltype") && Is(pos + kTwo, "(") &&
				m_match[pos + kTwo] != Invalid && m_match[pos + kTwo] < end)
			{
				const auto close = m_match[pos + kTwo];
				root             = Add(GrammarKind::TypeSpecifier, begin, close + 1, parent);
				ParseExpression(pos + kThree, close, root);
				pos = close + 1;
			}
			else if (m_tree.Tokens()[m_sig[pos]].kind == TokenKind::Identifier)
			{
				root = Add(GrammarKind::IdentifierExpression, pos, pos + 1, parent);
				++pos;
			}
			else if (first == "::" && pos + 1 < end &&
				m_tree.Tokens()[m_sig[pos + 1]].kind == TokenKind::Identifier)
			{
				// `::name`: the leading `::` anchors the name at global scope.
				root = Add(GrammarKind::IdentifierExpression, pos, pos + kTwo, parent);
				pos += kTwo;
			}
			else if (m_tree.Tokens()[m_sig[pos]].kind == TokenKind::Number ||
				m_tree.Tokens()[m_sig[pos]].kind == TokenKind::StringLiteral ||
				m_tree.Tokens()[m_sig[pos]].kind == TokenKind::CharacterLiteral ||
				m_tree.Tokens()[m_sig[pos]].kind == TokenKind::RawStringLiteral ||
				first == "true" || first == "false" || first == "nullptr")
			{
				root = Add(GrammarKind::LiteralExpression, pos, pos + 1, parent);
				++pos;
			}
			else if (first == "{" && m_match[pos] != Invalid && m_match[pos] < end)
			{
				root = Add(GrammarKind::LiteralExpression, pos, m_match[pos] + 1, parent);
				pos  = m_match[pos] + 1;
			}
			else
			{
				ReportExpectedPrimaryExpression(pos);
				root                   = Add(GrammarKind::ErrorExpression, pos, pos + 1, parent);
				m_last_expression_node = root;
				return pos + 1;
			}

			// `new`/`delete` expressions take a type/operand that must not be mistaken
			// for the start of the following declaration (e.g. `new int[5]` before `;`).
			bool operand_pending = first == "new" || first == "delete";
			if (first == "new" && pos < end && IsBuiltinType(Text(pos)))
			{
				const auto typeBegin = pos;
				while (pos < end && (IsBuiltinType(Text(pos)) || Is(pos, "const") || Is(pos, "volatile")))
				{
					++pos;
				}

				Add(GrammarKind::TypeSpecifier, typeBegin, pos, root);
				operand_pending = false;
			}

			while (pos < end)
			{
				if (m_stop.stop_requested())
				{
					m_tree.m_cancelled = true;
					return end;
				}

				const auto op = Text(pos);
				if ((op == "(" || op == "[") && m_match[pos] != Invalid && m_match[pos] < end)
				{
					const auto close = m_match[pos];
					const auto node_kind =
						op == "(" ? GrammarKind::CallExpression : GrammarKind::SubscriptExpression;
					const auto node = Add(node_kind, begin, close + 1, parent);
					if (root != Invalid)
					{
						m_tree.m_nodes_soa.parent[root] = static_cast<std::uint32_t>(node);
					}

					if (op == "(")
					{
						auto arg = pos + 1;
						while (arg < close)
						{
							const auto next = FindComma(arg, close);
							if (arg < next)
							{
								ParseExpression(arg, next, node);
							}

							arg = next + 1;
						}
					}
					else
					{
						ParseExpression(pos + 1, close, node);
					}

					pos  = close + 1;
					root = node;
					continue;
				}

				if (op == "." || op == "->" || op == "::")
				{
					if (pos + 1 >= end)
					{
						break;
					}

					auto memberBegin = pos + 1;
					if (Is(memberBegin, "template") || Is(memberBegin, "~"))
					{
						++memberBegin;
					}

					if (Is(memberBegin, "[") && Is(memberBegin + 1, ":") &&
						m_match[memberBegin] != Invalid && m_match[memberBegin] < end &&
						Is(m_match[memberBegin] - 1, ":"))
					{
						const auto close                = m_match[memberBegin];
						const auto node                 = Add(GrammarKind::MemberExpression, begin, close + 1, parent);
						m_tree.m_nodes_soa.parent[root] = static_cast<std::uint32_t>(node);
						const auto splice               = Add(GrammarKind::SpliceExpression, memberBegin, close + 1, node);
						ParseExpression(memberBegin + kTwo, close - 1, splice);
						pos  = close + 1;
						root = node;
						continue;
					}

					if (memberBegin >= end ||!IsIdentifierToken(memberBegin))
					{
						break;
					}

					const auto memberEnd = memberBegin + 1;
					const auto node      = Add(GrammarKind::MemberExpression, begin, memberEnd, parent);
					if (root != Invalid)
					{
						m_tree.m_nodes_soa.parent[root] = static_cast<std::uint32_t>(node);
					}

					Add(GrammarKind::IdentifierExpression, memberBegin, memberEnd, node);
					pos  = memberEnd;
					root = node;
					continue;
				}

				if (op == "<" && root != Invalid &&
					(static_cast<GrammarKind>(m_tree.m_nodes_soa.kind[root]) ==
					GrammarKind::IdentifierExpression ||
					static_cast<GrammarKind>(m_tree.m_nodes_soa.kind[root]) ==
					GrammarKind::MemberExpression ||
					static_cast<GrammarKind>(m_tree.m_nodes_soa.kind[root]) ==
					GrammarKind::TemplateIdExpression ||
					(first == "template" && static_cast<GrammarKind>(m_tree.m_nodes_soa.kind[root]) ==
					GrammarKind::SpliceExpression)))
				{
					const auto close = FindTemplateClose(pos,
						end < m_sig.size() && Is(end, ">>") ? end + 1 : end);
					const auto after_template = close == Invalid ? end : close + 1;
					const auto follows_template =
						after_template >= end || Is(after_template, "(") ||
						Is(after_template, "{") || Is(after_template, "::") ||
						Is(after_template, ",") || Is(after_template, ">") ||
						Is(after_template, ">>") || Is(after_template, ";") ||
						Is(after_template, ")") || Is(after_template, "]") ||
						Is(after_template, ".") || Is(after_template, "->") ||
						Is(after_template, "?") || Is(after_template, ":") ||
						Is(after_template, "||") || Is(after_template, "&&") ||
						Is(after_template, "|") || Is(after_template, "^") ||
						Is(after_template, "&") || Is(after_template, "==") ||
						Is(after_template, "!=") || Is(after_template, "<") ||
						Is(after_template, ">") || Is(after_template, "<=") ||
						Is(after_template, ">=") || Is(after_template, "<=>") ||
						Is(after_template, "<<") || Is(after_template, ">>") ||
						Is(after_template, "+") || Is(after_template, "-") ||
						Is(after_template, "*") || Is(after_template, "/") ||
						Is(after_template, "%") || Is(after_template, "++") ||
						Is(after_template, "--") || Is(after_template, "...") ||
						m_tree.Tokens()[m_sig[after_template]].kind == TokenKind::Identifier;
					if (close != Invalid && follows_template)
					{
						const auto node =
							Add(GrammarKind::TemplateIdExpression, begin, close + 1, parent);
						m_tree.m_nodes_soa.parent[root] = static_cast<std::uint32_t>(node);
						auto arg                        = pos + 1;
						while (arg < close)
						{
							const auto comma = FindComma(arg, close);
							if (comma == arg)
							{
								m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[arg]].offset,
										"expected template argument"});
								++arg;
								continue;
							}

							const auto argument =
								Add(GrammarKind::TemplateArgument, arg,
								comma == close && Is(close, ">>") ? comma + 1 : comma, node);
							if (arg < comma)
							{
								auto argumentEnd = comma;
								if (argumentEnd == close && Is(close, ">>"))
								{
									for (auto open = arg; open < argumentEnd; ++open)
									{
										if (Is(open, "<") && FindTemplateClose(open, argumentEnd + 1) == argumentEnd)
										{
											++argumentEnd;
											break;
										}
									}
								}

								if (Is(argumentEnd - 1, "..."))
								{
									--argumentEnd;
								}

								if (argumentEnd == arg)
								{
									m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[arg]].offset,
											"expected template argument before '...'"});
									Add(GrammarKind::ErrorExpression, arg, comma, argument);
								}
								else if (IsBuiltinType(Text(arg)))
								{
									const auto typeEnd = ParseDeclSpecifiers(arg, argumentEnd, argument);
									if (typeEnd < argumentEnd && Is(typeEnd, "(") &&
										!Is(typeEnd + 1, "*") && !Is(typeEnd + 1, "&") &&
										!Is(typeEnd + 1, "&&") && !Is(typeEnd + 1, "("))
									{
										ParseFunctionSuffix(typeEnd, argumentEnd, argument);
									}
									else if (typeEnd < argumentEnd)
									{
										ParseSingleDeclarator(typeEnd, argumentEnd, argument);
									}
								}
								else if (
									(Is(argumentEnd - 1, "&") || Is(argumentEnd - 1, "&&") ||
									Is(argumentEnd - 1, "*") || Is(argumentEnd - 1, "const") ||
									Is(argumentEnd - 1, "volatile")))
								{
									const auto type = Add(GrammarKind::TypeSpecifier, arg, argumentEnd, argument);
									auto typeEnd    = argumentEnd;
									while (typeEnd > arg &&
										(Is(typeEnd - 1, "&") || Is(typeEnd - 1, "&&") ||
										Is(typeEnd - 1, "*") || Is(typeEnd - 1, "const") ||
										Is(typeEnd - 1, "volatile")))
									{
										--typeEnd;
									}

									auto typeBegin = arg;
									while (typeBegin < typeEnd &&
										(Is(typeBegin, "const") || Is(typeBegin, "volatile") ||
										Is(typeBegin, "typename")))
									{
										++typeBegin;
									}

									if (typeBegin == typeEnd)
									{
										m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[arg]].offset,
												"expected type in template argument"});
										Add(GrammarKind::ErrorExpression, arg, argumentEnd, type);
									}
									else
									{
										ParseExpression(typeBegin, typeEnd, type);
									}
								}
								else
								{
									ParseExpression(arg, argumentEnd, argument);
								}
							}

							if (comma == close)
							{
								break;
							}

							arg = comma + 1;
						}

						pos  = close < end ? close + 1 : end;
						root = node;
						continue;
					}
				}

				if (op == "++" || op == "--")
				{
					const auto node = Add(GrammarKind::UnaryExpression, begin, pos + 1, parent);
					if (root != Invalid)
					{
						m_tree.m_nodes_soa.parent[root] = static_cast<std::uint32_t>(node);
					}

					++pos;
					root = node;
					continue;
				}

				if (op == "?" && minimum <= kThree)
				{
					const auto node = Add(GrammarKind::ConditionalExpression, begin, end, parent);
					if (root != Invalid)
					{
						m_tree.m_nodes_soa.parent[root] = static_cast<std::uint32_t>(node);
					}

					++pos;
					pos = ParseExpression(pos, end, node);
					if (Is(pos, ":"))
					{
						++pos;
					}

					pos = ParseExpression(pos, end, node, kTwo);
					SetNodeRange(node, begin, pos);
					root = node;
					continue;
				}

				// A user-defined literal suffix (`"abc"s`, `1_km`) only counts when it
				// directly touches the literal; otherwise an identifier here cannot
				// continue the expression and signals a missing ';'.
				if (m_tree.Tokens()[m_sig[pos]].kind == TokenKind::Identifier && pos > begin &&
					(m_tree.Tokens()[m_sig[pos - 1]].kind == TokenKind::Number ||
					m_tree.Tokens()[m_sig[pos - 1]].kind == TokenKind::StringLiteral ||
					m_tree.Tokens()[m_sig[pos - 1]].kind == TokenKind::CharacterLiteral ||
					m_tree.Tokens()[m_sig[pos - 1]].kind == TokenKind::RawStringLiteral))
				{
					const auto& previous = m_tree.Tokens()[m_sig[pos - 1]];
					const auto& current  = m_tree.Tokens()[m_sig[pos]];
					if (current.offset == previous.offset + previous.length)
					{
						++pos;
						continue;
					}
				}

				// C-style cast `(Type) operand` and `new`/`delete` operands: an
				// expression-start token after the type/keyword continues this
				// expression rather than starting a new declaration.
				const bool after_paren =
					root != Invalid && static_cast<GrammarKind>(m_tree.m_nodes_soa.kind[root]) ==
					GrammarKind::ParenthesizedExpression;
				const auto token_kind_here = m_tree.Tokens()[m_sig[pos]].kind;
				const bool operand_start =
					(token_kind_here == TokenKind::Identifier&& Precedence(op) == 0) ||
					token_kind_here == TokenKind::Number ||
					token_kind_here == TokenKind::StringLiteral ||
					token_kind_here == TokenKind::CharacterLiteral ||
					token_kind_here == TokenKind::RawStringLiteral || Is(pos, "::");
				if ((after_paren || operand_pending) && operand_start)
				{
					const auto operand_end = ParseExpression(pos, end, parent, kFourteen);
					if (operand_end > pos)
					{
						pos = operand_end;
						if (m_last_expression_node != Invalid)
						{
							root = m_last_expression_node;
						}

						operand_pending = false;
						continue;
					}
				}

				const int precedence = Precedence(op);
				if (precedence < minimum || precedence == 0)
				{
					break;
				}

				const auto node = Add(GrammarKind::BinaryExpression, begin, end, parent);
				if (root != Invalid)
				{
					m_tree.m_nodes_soa.parent[root] = static_cast<std::uint32_t>(node);
				}

				++pos;
				const bool right_associative = precedence == kTwo;
				if (pos >= end)
				{
					ReportExpectedPrimaryExpression(end);
				}
				else
				{
					pos = ParseExpression(
						pos, end, node, precedence +(right_associative ? 0 : 1));
				}

				SetNodeRange(node, begin, pos);
				root = node;
			}

			m_last_expression_node = root;
			if (minimum == 1 && m_tree.mWarnLogicalOp)
			{
				ReportLogicalOpWarnings(begin, pos);
			}

			return pos;
		}

		std::size_t ParseStaticAssert(std::size_t pos, std::size_t end, std::size_t parent)
		{
			if (!Is(pos + 1, "(") || m_match[pos + 1] == Invalid ||
				m_match[pos + 1] >= end ||!Is(m_match[pos + 1] + 1, ";"))
			{
				return pos;
			}

			const auto close = m_match[pos + 1];
			const auto node  = Add(GrammarKind::StaticAssertDeclaration, pos, close + kTwo, parent);
			const auto comma = FindComma(pos + kTwo, close);
			ParseExpression(pos + kTwo, comma, node);
			return close + kTwo;
		}

		bool ParseConstevalBlock(std::size_t& pos, std::size_t end, std::size_t parent)
		{
			if (!Is(pos, "consteval") ||!Is(pos + 1, "{"))
			{
				return false;
			}

			const auto begin    = pos;
			const auto close    = m_match[pos + 1];
			const auto blockEnd = close != Invalid && close < end ? close + 1 : end;
			const auto node     = Add(GrammarKind::ConstevalBlock, begin, blockEnd, parent);
			++pos;
			ParseCompound(pos, blockEnd, node);
			return true;
		}

		void ParseStatement(std::size_t& pos, std::size_t end, std::size_t parent)
		{
			while (IsAttributeStart(pos, end))
			{
				const auto close = m_match[pos];
				if (close == Invalid || close >= end)
				{
					break;
				}

				Add(GrammarKind::AttributeSpecifier, pos, close + 1, parent);
				pos = close + 1;
			}

			if (pos >= end)
			{
				return;
			}

			if (m_resolver != nullptr)
			{
				const auto next = TryMacroInvocation(pos, end, parent, true);
				if (next != Invalid)
				{
					pos = next;
					return;
				}
			}

			const auto start              = pos;
			const bool expansionStatement = Is(pos, "template") && Is(pos + 1, "for");
			if (expansionStatement)
			{
				if (m_tree.Standard() != CppStandard::Cpp26)
				{
					m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[pos]].offset,
							"expansion statements require C++26"});
				}

				++pos;
			}

			if (!m_switch_contexts.empty())
			{
				auto& switchContext = m_switch_contexts.back();
				if (switchContext.bodyNode == parent && !switchContext.firstCaseSeen &&
					switchContext.unreachableOffset == Invalid && !Is(pos, ";") &&
					!Is(pos, "static_assert") && !Is(pos, "consteval") &&
					!Is(pos, "case") && !Is(pos, "default"))
				{
					const auto semicolon = FindSemicolon(pos, end);
					const auto kind = semicolon < end
					? StatementKind(pos, semicolon + 1) : GrammarKind::Error;
					if (kind != GrammarKind::DeclarationStatement &&
						kind != GrammarKind::UsingDeclaration)
					{
						switchContext.unreachableOffset =
							m_tree.Tokens()[m_sig[pos]].offset;
					}
				}
			}

			if (Is(pos, "}"))
			{
				return;
			}

			if (Is(pos, ";"))
			{
				Add(GrammarKind::EmptyStatement, pos, pos + 1, parent);
				++pos;
				return;
			}

			if (ParseConstevalBlock(pos, end, parent))
			{
				return;
			}

			if (Is(pos, "{"))
			{
				ParseCompound(pos, end, parent);
				return;
			}

			if (Is(pos, "static_assert"))
			{
				const auto next = ParseStaticAssert(pos, end, parent);
				if (next != pos)
				{
					pos = next;
					return;
				}
			}

			const auto keyword = Text(pos);
			if (keyword == "case" || keyword == "default")
			{
				if (HasEnclosingSwitch(parent) && !m_switch_contexts.empty())
				{
					m_switch_contexts.back().firstCaseSeen = true;
				}

				if (!HasEnclosingSwitch(parent))
				{
					m_tree.m_diagnostics.push_back(
						{m_tree.Tokens()[m_sig[pos]].offset,
							"case label not within a switch statement"});
				}
				else if (keyword == "default" && !m_switch_contexts.empty())
				{
					const auto offset = m_tree.Tokens()[m_sig[pos]].offset;
					if (m_switch_contexts.back().firstDefault != Invalid)
					{
						m_tree.m_diagnostics.push_back({offset,
								"multiple default labels in one switch"});
					}
					else
					{
						m_switch_contexts.back().firstDefault = offset;
					}
				}
				else if (keyword == "case" && !m_switch_contexts.empty())
				{
					for (auto name = pos + 1; name < end && !Is(name, ":"); ++name)
					{
						if (IsIdentifierToken(name))
						{
							m_switch_contexts.back().caseNames.emplace_back(Text(name));
						}
					}
				}

				auto colon = pos + 1;
				while (colon < end && !Is(colon, ":") && !Is(colon, "}"))
				{
					if ((Is(colon, "(") || Is(colon, "[") || Is(colon, "{")) &&
						m_match[colon] != Invalid)
					{
						colon = m_match[colon] + 1;
					}
					else
					{
						++colon;
					}
				}

				if (keyword == "case" && HasEnclosingSwitch(parent) &&
					!m_switch_contexts.empty())
				{
					if (auto value = CaseIntegerValue(pos + 1, colon))
					{
						auto& values = m_switch_contexts.back().caseIntegerValues;
						if (std::find(values.begin(), values.end(), *value) != values.end())
						{
							m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[pos]].offset,
									"duplicate case value"});
						}
						else
						{
							values.push_back(std::move(*value));
						}
					}
				}

				if (Is(colon, ":"))
				{
					++colon;
				}
				else
				{
					m_tree.m_diagnostics.push_back(
						{m_tree.Tokens()[m_sig[pos]].offset, "expected ':' after case label"});
				}

				if (HasEnclosingSwitch(parent) && !m_switch_contexts.empty())
				{
					auto& switchContext = m_switch_contexts.back();
					if (switchContext.lastCaseBodyBegin != Invalid)
					{
						CheckImplicitFallthrough(switchContext.lastCaseBodyBegin, pos, parent);
					}

					switchContext.lastCaseBodyBegin = colon;
				}

				Add(GrammarKind::CaseLabel, pos, colon, parent);
				pos = colon;
				return;
			}

			if (IsIdentifierToken(pos) && Is(pos + 1, ":"))
			{
				const auto label = Add(GrammarKind::LabelStatement, pos, pos + 2, parent);
				pos += 2;
				if (pos < end && !Is(pos, "}"))
				{
					ParseStatement(pos, end, label);
				}

				const auto past = pos > start ? m_sig[pos - 1] + 1 : m_sig[start] + 2;
				m_tree.m_nodes_soa.token_count[label] =
					past - m_tree.m_nodes_soa.first_token[label];
				return;
			}

			if (keyword == "do")
			{
				const auto node = Add(GrammarKind::DoStatement, pos, pos + 1, parent);
				++pos;
				if (pos < end)
				{
					if (m_tree.mWarnEmptyBody && Is(pos, ";"))
					{
						ReportEmptyBody(pos, "do");
					}

					ParseStatement(pos, end, node);
				}

				if (Is(pos, "while"))
				{
					++pos;
					if (Is(pos, "(") && m_match[pos] != Invalid)
					{
						pos = SkipGroup(pos, end);
					}

					if (Is(pos, ";"))
					{
						++pos;
					}
				}
				else
				{
					m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[start]].offset,
							"expected while after do statement"});
				}

				const auto past =
					pos > start ? m_sig[pos - 1] + 1 : m_tree.m_nodes_soa.first_token[node];
				m_tree.m_nodes_soa.token_count[node] = past - m_tree.m_nodes_soa.first_token[node];
				return;
			}

			if (keyword == "try")
			{
				const auto node = Add(GrammarKind::TryStatement, pos, pos + 1, parent);
				++pos;
				if (pos < end && Is(pos, "{"))
				{
					ParseStatement(pos, end, node);
				}

				while (Is(pos, "catch"))
				{
					const auto catch_start = pos++;
					if (Is(pos, "(") && m_match[pos] != Invalid)
					{
						const auto close = m_match[pos];
						// `catch (...)` declares nothing; any other parameter list
						// declares one variable (`catch (const E& e)`) visible in
						// the handler body.
						if (close > pos + 1 && !(close == pos + 2 && Is(pos + 1, "...")))
						{
							const auto decl =
								Add(GrammarKind::DeclarationStatement, pos + 1, close, node);
							AddDeclarationDetails(pos + 1, close, decl);
							RegisterNodes(decl, m_tree.m_nodes_soa.size());
						}

						pos = SkipGroup(pos, end);
					}

					if (pos < end && Is(pos, "{"))
					{
						ParseStatement(pos, end, node);
					}
					else
					{
						m_tree.m_diagnostics.push_back(
							{m_tree.Tokens()[m_sig[catch_start]].offset,
								"expected compound statement after catch clause"});
					}
				}

				const auto past =
					pos > start ? m_sig[pos - 1] + 1 : m_tree.m_nodes_soa.first_token[node];
				m_tree.m_nodes_soa.token_count[node] = past - m_tree.m_nodes_soa.first_token[node];
				return;
			}

			const bool control =
				keyword == "if" || keyword == "while" || keyword == "for" || keyword == "switch";
			if (control)
			{
				const auto kind = keyword == "if" ? GrammarKind::IfStatement
				: keyword == "switch" ? GrammarKind::SwitchStatement
				: GrammarKind::LoopStatement;
				const auto node = Add(kind, start, start + 1, parent);
				if (keyword == "switch")
				{
					SwitchContext context;
					context.node          = node;
					context.warningOffset = m_tree.Tokens()[m_sig[start]].offset;
					m_switch_contexts.push_back(std::move(context));
				}

				m_block_starts.push_back(
					m_block_names.size()); // `for (int i...)` is visible to the body only
				++pos;
				if (keyword == "if")
				{
					// `if constexpr (c)`, `if consteval {}` and `if !consteval {}`.
					if (Is(pos, "constexpr") || Is(pos, "consteval"))
					{
						++pos;
					}
					else if (Is(pos, "!") && Is(pos + 1, "consteval"))
					{
						pos += 2;
					}
				}

				if (expansionStatement && (!Is(pos, "(") ||!Is(pos + 1, "constexpr")))
				{
					m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[start]].offset,
							"expected constexpr declaration in expansion statement"});
				}

				std::size_t condition_open = Invalid;
				if (Is(pos, "(") && m_match[pos] != Invalid)
				{
					condition_open   = pos;
					const auto close = m_match[pos];
					if (keyword == "switch" && close == pos + 2 &&
						IsIdentifierToken(pos + 1) && !m_switch_contexts.empty())
					{
						m_switch_contexts.back().selectorName = Text(pos + 1);
					}

					if (keyword == "switch" && !m_switch_contexts.empty())
					{
						m_switch_contexts.back().warningOffset = pos + 1 < close
						? m_tree.Tokens()[m_sig[pos + 1]].offset
						: m_tree.Tokens()[m_sig[start]].offset;
					}

					if (keyword == "for")
					{
						const auto first_sep = FindSemicolon(pos + 1, close);
						if (first_sep < close)
						{
							const auto second_sep = FindSemicolon(first_sep + 1, close);
							if (StatementKind(pos + 1, first_sep) ==
								GrammarKind::DeclarationStatement)
							{
								const auto init = Add(GrammarKind::DeclarationStatement, pos + 1,
									first_sep, node);
								AddDeclarationDetails(pos + 1, first_sep, init);
								RegisterNodes(init, m_tree.m_nodes_soa.size());
							}
							else if (first_sep > pos + 1)
							{
								ParseExpression(pos + 1, first_sep, node);
							}

							if (second_sep < close && second_sep > first_sep + 1)
							{
								ParseExpression(first_sep + 1, second_sep, node);
							}

							if (second_sep < close && second_sep + 1 < close)
							{
								ParseExpression(second_sep + 1, close, node);
							}
						}
						else
						{
							auto colon = pos + 1;
							while (colon < close && !Is(colon, ":"))
							{
								if ((Is(colon, "(") || Is(colon, "[") || Is(colon, "{")) &&
									m_match[colon] != Invalid)
								{
									colon = m_match[colon] + 1;
								}
								else
								{
									++colon;
								}
							}

							if (colon < close)
							{
								const auto init =
									Add(GrammarKind::DeclarationStatement, pos + 1, colon, node);
								AddDeclarationDetails(pos + 1, colon, init);
								RegisterNodes(init, m_tree.m_nodes_soa.size());
								if (colon + 1 < close)
								{
									ParseExpression(colon + 1, close, node);
								}
							}
							else
							{
								ParseExpression(pos + 1, close, node);
							}
						}
					}
					else
					{
						// `if`/`switch` init-statement (`if (int x = 0; x)`) and
						// condition-declarations (`if (int x = f())`,
						// `while (int x = f())`): model the declaration like the
						// `for` header above so the name binds. Anything else
						// keeps the old expression-only behavior.
						const auto sep      = FindSemicolon(pos + 1, close);
						const auto init_end = sep < close ? sep : close;
						const bool is_decl =
							StatementKind(pos + 1, init_end) == GrammarKind::DeclarationStatement;
						if (is_decl)
						{
							const auto init =
								Add(GrammarKind::DeclarationStatement, pos + 1, init_end, node);
							AddDeclarationDetails(pos + 1, init_end, init);
							RegisterNodes(init, m_tree.m_nodes_soa.size());
							if (sep < close && sep + 1 < close)
							{
								ParseExpression(sep + 1, close, node);
							}
							else if (sep < close)
							{
								ReportExpectedPrimaryExpression(close);
							}
						}
						else if (pos + 1 < close)
						{
							ParseExpression(pos + 1, close, node);
						}
						else
						{
							ReportExpectedPrimaryExpression(close);
						}
					}

					if (keyword == "if" || keyword == "while" || keyword == "switch")
					{
						ReportParenthesesWarnings(condition_open + 1, close);
					}

					pos = close + 1;
				}

				const auto body_begin = pos;
				if (m_tree.mWarnEmptyBody && keyword == "if" && Is(body_begin, ";"))
				{
					ReportEmptyBody(body_begin, "if");
				}

				if (pos < end && !Is(pos, "}"))
				{
					ParseStatement(pos, end, node);
				}

				if (keyword == "if" || keyword == "while" || keyword == "for")
				{
					CheckMisleadingIndentation(start, body_begin, pos, keyword);
				}

				if (keyword == "if" && m_tree.mWarnDanglingElse &&
					condition_open != Invalid && Is(body_begin, "if"))
				{
					auto nested  = body_begin;
					bool hasElse = false;
					while (nested < pos)
					{
						if (Is(nested, "else"))
						{
							hasElse = true;
							break;
						}

						if ((Is(nested, "(") || Is(nested, "[") || Is(nested, "{")) &&
							m_match[nested] != Invalid && m_match[nested] > nested)
						{
							nested = m_match[nested] + 1;
						}
						else
						{
							++nested;
						}
					}

					if (hasElse)
					{
						const bool warningAsError = m_tree.mErrorDanglingElse;
						m_tree.m_diagnostics.push_back({
								m_tree.Tokens()[m_sig[condition_open]].offset,
								warningAsError
								? "suggest explicit braces to avoid ambiguous 'else' [-Werror=dangling-else]"
								: "suggest explicit braces to avoid ambiguous 'else' [-Wdangling-else]",
								warningAsError ? GrammarDiagnosticSeverity::Error
								: GrammarDiagnosticSeverity::Warning,
								"syntax/dangling-else"});
					}
				}

				if (keyword == "if" && Is(pos, "else"))
				{
					++pos;
					if (m_tree.mWarnEmptyBody && Is(pos, ";"))
					{
						ReportEmptyBody(pos, "else");
					}

					if (pos < end && !Is(pos, "}"))
					{
						ParseStatement(pos, end, node);
					}
				}

				const auto past =
					pos > start ? m_sig[pos - 1] + 1 : m_tree.m_nodes_soa.first_token[node];
				m_tree.m_nodes_soa.token_count[node] = past - m_tree.m_nodes_soa.first_token[node];
				PopBlock();
				if (keyword == "switch")
				{
					auto& switchContext = m_switch_contexts.back();
					if (m_tree.mWarnSwitchUnreachable && switchContext.firstCaseSeen &&
						switchContext.unreachableOffset != Invalid)
					{
						const bool warningAsError = m_tree.mErrorSwitchUnreachable;
						const auto option = warningAsError ? "-Werror=switch-unreachable"
						: "-Wswitch-unreachable";
						m_tree.m_diagnostics.push_back({switchContext.unreachableOffset,
								std::string("statement will never be executed [") + option + "]",
								warningAsError ? GrammarDiagnosticSeverity::Error
								: GrammarDiagnosticSeverity::Warning,
								"syntax/switch-unreachable"});
					}

					if (!switchContext.selectorName.empty() &&
						(m_tree.mWarnSwitch || m_tree.mWarnSwitchEnum))
					{
						for (std::size_t enumNode = 0; enumNode < m_tree.m_nodes_soa.size(); ++enumNode)
						{
							if (m_tree.m_nodes_soa.Kind(enumNode) != GrammarKind::RecordDefinition)
							{
								continue;
							}

							const auto enumSig = SigOf(m_tree.m_nodes_soa.FirstToken(enumNode));
							if (enumSig >= m_sig.size() ||!Is(enumSig, "enum"))
							{
								continue;
							}

							const auto enumName = TagNameAt(enumSig);
							if (enumName.empty())
							{
								continue;
							}

							std::size_t enumOpen = enumSig + 1;
							while (enumOpen < m_sig.size() && !Is(enumOpen, "{"))
							{
								++enumOpen;
							}

							if (enumOpen >= m_sig.size() || m_match[enumOpen] == Invalid)
							{
								continue;
							}

							std::vector<std::string_view> enumValues;
							auto valueBegin      = enumOpen + 1;
							const auto enumClose = m_match[enumOpen];
							while (valueBegin < enumClose)
							{
								const auto valueEnd = FindComma(valueBegin, enumClose);
								for (auto name = valueBegin; name < valueEnd; ++name)
								{
									if (IsIdentifierToken(name))
									{
										enumValues.push_back(Text(name));
										break;
									}
								}

								valueBegin = valueEnd + 1;
							}

							bool selectorHasEnumType = false;
							for (std::size_t use = 0; use < m_sig.size(); ++use)
							{
								if (Text(use) != switchContext.selectorName ||
									m_tree.Tokens()[m_sig[use]].offset > switchContext.warningOffset)
								{
									continue;
								}

								for (std::size_t type = use; type > 0 && use - type < 6; --type)
								{
									if (Text(type - 1) == enumName)
									{
										selectorHasEnumType = true;
										break;
									}
								}

								if (selectorHasEnumType)
								{
									break;
								}
							}

							if (!selectorHasEnumType)
							{
								continue;
							}

							for (const auto enumValue : enumValues)
							{
								if (std::find(switchContext.caseNames.begin(), switchContext.caseNames.end(),
									enumValue) != switchContext.caseNames.end() ||
									(m_tree.mWarnSwitch && !m_tree.mWarnSwitchEnum &&
									switchContext.firstDefault != Invalid))
								{
									continue;
								}

								const bool warningAsError = m_tree.mWarnSwitchEnum
								? m_tree.mErrorSwitchEnum : m_tree.mErrorSwitch;
								const auto option = m_tree.mWarnSwitchEnum
								? (warningAsError ? "-Werror=switch-enum" : "-Wswitch-enum")
								: (warningAsError ? "-Werror=switch" : "-Wswitch");
								m_tree.m_diagnostics.push_back({switchContext.warningOffset,
										"enumeration value '" + std::string(enumValue) +
										"' not handled in switch [" + option + "]",
										warningAsError ? GrammarDiagnosticSeverity::Error
										: GrammarDiagnosticSeverity::Warning,
										"syntax/switch-enum"});
							}

							break;
						}
					}

					if (m_tree.mWarnSwitchDefault &&
						m_switch_contexts.back().firstDefault == Invalid)
					{
						const bool warningAsError = m_tree.mErrorSwitchDefault;
						const auto option = warningAsError ? "-Werror=switch-default"
						: "-Wswitch-default";
						m_tree.m_diagnostics.push_back({m_switch_contexts.back().warningOffset,
								std::string("switch missing default case [") + option + "]",
								warningAsError ? GrammarDiagnosticSeverity::Error
								: GrammarDiagnosticSeverity::Warning,
								"syntax/switch-default"});
					}

					m_switch_contexts.pop_back();
				}

				return;
			}

			const auto semicolon = FindSemicolon(pos, end);
			if (semicolon < end)
			{
				if (StatementKind(start, semicolon + 1) == GrammarKind::DeclarationStatement)
				{
					for (auto i = start + 1; i < semicolon; ++i)
					{
						if ((Is(i, "(") || Is(i, "[") || Is(i, "{")) && m_match[i] != Invalid &&
							m_match[i] > i)
						{
							i = m_match[i];
							continue;
						}

						if (Is(i, "return") || Is(i, "co_return"))
						{
							m_tree.m_diagnostics.push_back(
								{m_tree.Tokens()[m_sig[i]].offset,
									"expected ';' before return statement"});
							Add(GrammarKind::Error, start, i, parent);
							pos = i;
							return;
						}
					}
				}

				// An unterminated statement cannot cross a preprocessor directive
				// or swallow a `return`: a `;`-less statement macro (X-macro lists
				// such as `HEIMDALL_TOK_LIST(...)`) would otherwise absorb the
				// directive and the following `return` into one expression
				// statement, losing the return and tripping `cpp/missing-return`.
				// A leading `name:` is a label, whose statement runs to its own
				// `;`, so it is not an interruption.
				const bool labeled = IsIdentifierToken(start) && start + 1 < semicolon &&
					Is(start + 1, ":");
				std::size_t interrupt = semicolon;
				if (!labeled)
				{
					for (auto i = start + 1; i < semicolon; ++i)
					{
						if ((Is(i, "(") || Is(i, "[") || Is(i, "{")) && m_match[i] != Invalid &&
							m_match[i] > i)
						{
							i = m_match[i];
							continue;
						}

						if (Is(i, "return") || Is(i, "co_return") || IsDirective(i))
						{
							interrupt = i;
							break;
						}
					}
				}

				if (interrupt < semicolon)
				{
					if (IsIdentifierToken(start) && start + 1 < interrupt && Is(start + 1, "(") &&
						m_match[start + 1] != Invalid && m_match[start + 1] + 1 == interrupt)
					{
						// `NAME(args)` with no `;` before a directive or a return
						// is a statement macro whose expansion carries its own
						// terminators: keep it opaque so the code after it still
						// parses instead of vanishing into an expression error.
						Add(GrammarKind::MacroInvocation, start, interrupt, parent);
						pos = interrupt;
						return;
					}

					if (Is(interrupt, "return") || Is(interrupt, "co_return"))
					{
						m_tree.m_diagnostics.push_back(
							{m_tree.Tokens()[m_sig[interrupt]].offset,
								"expected ';' before return statement"});
					}
					else
					{
						m_tree.m_diagnostics.push_back(
							{m_tree.Tokens()[m_sig[interrupt]].offset,
								"expected ';' before directive"});
					}

					Add(GrammarKind::Error, start, interrupt, parent);
					pos = interrupt;
					return;
				}

				pos             = semicolon + 1;
				const auto kind = StatementKind(start, pos);
				const auto node = Add(kind, start, pos, parent);
				if (Is(start, "break") && !HasBreakOrContinueTarget(parent, false))
				{
					m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[start]].offset,
							"break statement not within loop or switch"});
				}
				else if (Is(start, "continue") && !HasBreakOrContinueTarget(parent, true))
				{
					m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[start]].offset,
							"continue statement not within a loop"});
				}

				auto expression_begin = start;
				if (kind == GrammarKind::ReturnStatement)
				{
					++expression_begin;
				}

				if (expression_begin < semicolon && (kind == GrammarKind::ReturnStatement ||
					kind == GrammarKind::ExpressionStatement))
				{
					const auto expr_end = ParseExpression(expression_begin, semicolon, node);
					// Tokens left over that look like the next statement mean the `;`
					// is missing: report it, shrink this node, and resume parsing from
					// the leftover so the following statement stands on its own.
					if (expr_end > expression_begin && expr_end < semicolon &&
						LooksLikeDeclarationStart(expr_end, semicolon))
					{
						m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[expr_end]].offset,
								std::string("expected ';' before '") +
								std::string(Text(expr_end)) + "'"});
						SetNodeRange(node, start, expr_end);
						pos = expr_end;
					}
				}

				if (kind == GrammarKind::DeclarationStatement)
				{
					AddDeclarationDetails(start, semicolon, node);
				}

				return;
			}

			if (Is(pos, "}"))
			{
				return;
			}

			if (end > start && Precedence(Text(end - 1)) > 0)
			{
				ReportExpectedPrimaryExpression(end);
			}

			m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[start]].offset,
					"expected ';' before end of compound statement"});
			while (pos < end && !Is(pos, "}") && !Is(pos, ";"))
			{
				++pos;
			}

			if (Is(pos, ";"))
			{
				++pos;
			}

			if (pos == start)
			{
				++pos;
			}

			Add(GrammarKind::Error, start, pos, parent);
		}

		std::size_t ParseCompound(std::size_t& pos, std::size_t end, std::size_t parent)
		{
			if (mGrammarDepth >= kMaxGrammarDepth)
			{
				const auto node = Add(GrammarKind::Error, pos, end, parent);
				m_tree.m_diagnostics.push_back(
					{m_tree.Tokens()[m_sig[pos]].offset, "maximum grammar nesting exceeded"});
				pos = end;
				return node;
			}

			const DepthGuard depth(mGrammarDepth);
			const auto start = pos++;
			const auto node  = Add(GrammarKind::CompoundStatement, start, start + 1, parent);
			if (!m_switch_contexts.empty() && m_switch_contexts.back().node == parent)
			{
				m_switch_contexts.back().bodyNode = node;
			}

			m_block_starts.push_back(m_block_names.size());
			if (parent < m_tree.m_nodes_soa.size() &&
				static_cast<GrammarKind>(m_tree.m_nodes_soa.kind[parent]) ==
				GrammarKind::FunctionDefinition)
			{
				DeclareParameters(parent);
			}

			while (pos < end && !Is(pos, "}"))
			{
				if (m_stop.stop_requested())
				{
					m_tree.m_cancelled = true;
					pos                = end;
					break;
				}

				const auto before       = pos;
				const auto nodes_before = m_tree.m_nodes_soa.size();
				if (IsDirective(pos))
				{
					pos = SkipDirective(pos, end, node);
				}
				else
				{
					ParseStatement(pos, end, node);
					// Only statements that can declare something are worth scanning.
					if (nodes_before < m_tree.m_nodes_soa.size())
					{
						const auto first_kind =
							static_cast<GrammarKind>(m_tree.m_nodes_soa.kind[nodes_before]);
						if (first_kind == GrammarKind::DeclarationStatement ||
							first_kind == GrammarKind::RecordDefinition ||
							first_kind == GrammarKind::UsingDeclaration ||
							first_kind == GrammarKind::Declaration)
						{
							RegisterNodes(nodes_before, m_tree.m_nodes_soa.size());
						}
					}
				}

				if (pos == before)
				{
					++pos;
				}
			}

			if (pos < end && Is(pos, "}"))
			{
				++pos;
			}
			else
			{
				m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[start]].offset,
						"expected '}' to close compound statement"});
			}

			PopBlock();

			auto& record = m_tree.m_nodes_soa;
			const auto past = pos > start && pos - 1 < m_sig.size() ? m_sig[pos - 1] + 1
			: record.first_token[node];
			record.token_count[node] = past - record.first_token[node];
			return node;
		}

		// Enum bodies hold comma-separated enumerators (`A, B = expr`), not the
		// semicolon-terminated declarations that ordinary record scopes expect.
		void ParseEnumerators(std::size_t begin, std::size_t end, std::size_t parent)
		{
			auto pos = begin;
			while (pos < end)
			{
				if (IsDirective(pos))
				{
					pos = SkipDirective(pos, end, parent);
					continue;
				}

				const auto comma = FindComma(pos, end);
				const auto stop  = comma < end ? comma : end;
				if (stop > pos)
				{
					const auto enumerator = Add(GrammarKind::Enumerator, pos, stop, parent);
					auto name             = SkipAttributes(pos, stop, enumerator);
					if (IsIdentifierToken(name) && name < stop)
					{
						Add(GrammarKind::DeclaredName, name, name + 1, enumerator);
						++name;
						name = SkipAttributes(name, stop, enumerator);
					}

					// An explicit value ends the enumerator; track the consumed extent
					// so a missing comma is caught below instead of swallowing the next
					// enumerator into this one.
					auto consumed = name;
					for (auto i = name; i < stop; ++i)
					{
						if (Is(i, "="))
						{
							consumed = ParseExpression(i + 1, stop, enumerator);
							break;
						}
					}

					// Skip trailing attributes without emitting: only an identifier can
					// start the next enumerator here.
					auto rest = consumed;
					while (IsAttributeStart(rest, stop))
					{
						const auto outer_close = m_match[rest];
						if (outer_close == Invalid || outer_close >= stop)
						{
							break;
						}

						rest = outer_close + 1;
					}

					// Tokens left over that look like another enumerator mean the
					// separating comma was forgotten: report it, shrink this node,
					// and re-parse the remainder as its own enumerator.
					if (rest > pos && rest < stop && IsIdentifierToken(rest))
					{
						m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[rest]].offset,
								std::string("expected ',' before '") +
								std::string(Text(rest)) + "'"});
						SetNodeRange(enumerator, pos, rest);
						pos = rest;
						continue;
					}
				}

				if (comma >= end)
				{
					break;
				}

				pos = comma + 1;
			}
		}

		// True when every bracket in sig range [begin, end) is matched inside it,
		// so the range's parse cannot depend on delimiters outside of it.
		bool BracketsClosedWithin(std::size_t begin, std::size_t end) const
		{
			for (auto i = begin; i < end; ++i)
			{
				const auto text = Text(i);
				if (text.size() == 1 &&
					(text[0] == '(' || text[0] == '[' || text[0] == '{' || text[0] == ')' ||
					text[0] == ']' || text[0] == '}') &&
					(m_match[i] == Invalid || m_match[i] < begin || m_match[i] >= end))
				{
					return false;
				}
			}

			return true;
		}

		// ---- names: what is a type, what is a value -----------------------------
		//
		// The grammar reads `a * b;` as a declaration and `(a)x` as a parenthesized
		// expression because, from token shapes alone, both are possible. A compiler
		// settles it by looking the name up while it parses; so does this parser. It
		// registers the names it has already parsed (types and values, in block
		// scopes and at file level) and asks the TypeNameOracle about the rest (the
		// included headers). A name nobody knows keeps the shape-based reading, so
		// missing information never changes what the parser did before.
		static constexpr std::uint8_t kNameType  = 1;
		static constexpr std::uint8_t kNameValue = 2;

		static std::uint64_t HashName(std::string_view name)
		{
			std::uint64_t hash = 14695981039346656037ull;
			for (const char c : name)
			{
				hash ^= static_cast<unsigned char>(c);
				hash *= 1099511628211ull;
			}

			return hash;
		}

		// What one entry contributes to the order-independent hash of the table.
		static std::uint64_t MixEntry(std::uint64_t hash, std::uint8_t flags)
		{
			hash = (hash ^(static_cast<std::uint64_t>(flags) * 0x9E3779B97F4A7C15ull)) *
				0xBF58476D1CE4E5B9ull;
			return hash ^(hash >> 32);
		}

		template <typename Slots>
		static auto* FindSlotIn(Slots& slots, std::string_view name, std::uint64_t hash)
		{
			using SlotPtr = decltype(slots.data());
			if (slots.empty())
			{
				return static_cast<SlotPtr>(nullptr);
			}

			const std::size_t mask = slots.size() - 1;
			for (std::size_t i = hash & mask;; i = (i + 1) & mask)
			{
				auto& slot = slots[i];
				if (slot.flags == 0)
				{
					return &slot; // empty: where it would go
				}

				if (slot.hash == hash && slot.name == name)
				{
					return &slot;
				}
			}
		}

		NameSlot* FindSlot(std::string_view name, std::uint64_t hash)
		{
			return FindSlotIn(m_slots, name, hash);
		}

		const NameSlot* FindSlot(std::string_view name, std::uint64_t hash) const
		{
			return FindSlotIn(m_slots, name, hash);
		}

		void Declare(std::string_view name, std::uint8_t flags)
		{
			if (name.empty())
			{
				return;
			}

			if (!m_block_starts.empty())
			{
				m_block_names.push_back({name, flags});
				return;
			}

			if (m_slot_count * 10 >= m_slots.size() * 7)
			{
				std::vector<NameSlot> old(m_slots.empty() ? 64 : m_slots.size() * 2);
				old.swap(m_slots);
				for (const NameSlot& slot : old)
				{
					if (slot.flags != 0)
					{
						*FindSlot(slot.name, slot.hash) = slot;
					}
				}
			}

			const std::uint64_t hash  = HashName(name);
			NameSlot* slot            = FindSlot(name, hash);
			const std::uint8_t before = slot->flags;
			const auto merged         = static_cast<std::uint8_t>(before | flags);
			if (merged == before)
			{
				return;
			}

			if (before == 0)
			{
				slot->name = name;
				slot->hash = hash;
				++m_slot_count;
			}
			else
			{
				m_names_hash ^= MixEntry(hash, before);
			}

			slot->flags = merged;
			// Order-independent, so a replay of reused items reaches the same hash.
			m_names_hash ^= MixEntry(hash, merged);
		}

		// 0 when unknown; kNameType or kNameValue when the innermost declaration
		// says so; both bits when the file declares the name both ways.
		std::uint8_t ClassOf(std::string_view name) const
		{
			for (auto entry = m_block_names.rbegin(); entry != m_block_names.rend(); ++entry)
			{
				if (entry->name == name)
				{
					return entry->flags;
				}
			}

			if (!m_slots.empty())
			{
				const NameSlot* slot = FindSlot(name, HashName(name));
				if (slot->flags != 0)
				{
					return slot->flags;
				}
			}

			return m_oracle != nullptr && m_oracle->IsType(name) ? kNameType : std::uint8_t
			{
				0
			};
		}

		std::string_view RawText(std::uint32_t token) const
		{
			const auto& t = m_tree.Tokens()[token];
			return m_tree.m_source.substr(t.offset, t.length);
		}

		static bool StartsTag(std::string_view word)
		{
			return word == "class" || word == "struct" || word == "union" || word == "enum" ||
				word == "typedef";
		}

		std::size_t SigOf(std::uint32_t token) const
		{
			return static_cast<std::size_t>(
				std::lower_bound(m_sig.begin(), m_sig.end(), token) - m_sig.begin());
		}

		// Name introduced by `class X`, `struct [[a]] X`, `enum class X`, `union X`
		// starting at sig index `begin` (the keyword may be preceded by `typedef`).
		std::string_view TagNameAt(std::size_t begin) const
		{
			std::size_t i = begin;
			if (Is(i, "typedef"))
			{
				++i;
			}

			if (!(Is(i, "class") || Is(i, "struct") || Is(i, "union") || Is(i, "enum")))
			{
				return {};
			}

			const bool is_enum = Is(i, "enum");
			++i;
			if (is_enum && (Is(i, "class") || Is(i, "struct")))
			{
				++i;
			}

			while (i < m_sig.size() && (IsAttributeStart(i, m_sig.size()) || Is(i, "alignas")))
			{
				if (Is(i, "alignas"))
				{
					i = Is(i + 1, "(") && m_match[i + 1] != Invalid ? m_match[i + 1] + 1 : i + 1;
				}
				else
				{
					const auto close = m_match[i];
					i                = close != Invalid && close > i ? close + 1 : i + 1;
					// `[[` ... `]]`: skip the inner pair too
					if (i < m_sig.size() && Is(i, "]"))
					{
						++i;
					}
				}
			}

			if (i < m_sig.size() && IsIdentifierToken(i) && m_sig_tok[i] == Tok::None &&
				!Is(i + 1, "::"))
			{
				return Text(i);
			}

			return {};
		}

		// Registers the names the nodes in [from, to) declare: types, variables,
		// functions, enumerators. Function bodies, lambdas and parameter lists are
		// skipped: their names belong to the block scopes opened by ParseCompound.
		void RegisterNodes(std::size_t from, std::size_t to)
		{
			const auto& nodes = m_tree.m_nodes_soa;
			to                = std::min(to, nodes.size());
			for (std::size_t n = from; n < to; ++n)
			{
				const std::uint32_t first = nodes.first_token[n];
				const auto kind           = static_cast<GrammarKind>(nodes.kind[n]);
				switch (kind)
				{
				case GrammarKind::CompoundStatement:
				case GrammarKind::LambdaExpression:
				case GrammarKind::ParameterDeclaration:
				{
					// Everything inside starts before `limit`, and whatever follows starts at
					// or after it: the end of the subtree is found by bisection instead of a
					// walk.
					const std::uint32_t limit = first + nodes.token_count[n];
					std::size_t low           = n + 1;
					std::size_t high          = to;
					while (low < high)
					{
						const std::size_t mid = low +(high - low) / 2;
						if (nodes.first_token[mid] < limit)
						{
							low = mid + 1;
						}
						else
						{
							high = mid;
						}
					}

					n = low - 1;
					break;
				}
				case GrammarKind::RecordDefinition:
					Declare(TagNameAt(SigOf(first)), kNameType);
					break;
				case GrammarKind::UsingDeclaration:
				{
					const auto head = SigOf(first);
					if (Is(head, "using") && IsIdentifierToken(head + 1) && Is(head + 2, "="))
					{
						Declare(Text(head + 1), kNameType);
					}

					break;
				}
				case GrammarKind::Declaration:
				case GrammarKind::DeclarationStatement:
					// `struct Foo;` and `typedef struct Foo Bar;` name types too.
					if (StartsTag(RawText(first)))
					{
						Declare(TagNameAt(SigOf(first)), kNameType);
					}

					break;
				case GrammarKind::Enumerator:
					Declare(RawText(first), kNameValue);
					break;
				case GrammarKind::DeclaredName:
				{
					const auto declarator = nodes.parent[n];
					if (declarator >= nodes.size() ||
						static_cast<GrammarKind>(nodes.kind[declarator]) !=
						GrammarKind::Declarator)
					{
						break;
					}

					// One token: unqualified. `A::f` is a member defined out of line, already
					// known.
					if (nodes.token_count[n] != 1 ||
						m_tree.Tokens()[first].kind != TokenKind::Identifier)
					{
						break;
					}

					// Climb out of the declarator to the declaration that owns it. Only a
					// plain variable declaration records a value: functions are not recorded
					// (a constructor shares its class's name, and `f * x;` is never a
					// declaration of something called f), nor are parameters.
					std::size_t owner = nodes.parent[n];
					while (owner < nodes.size())
					{
						const auto owner_kind = static_cast<GrammarKind>(nodes.kind[owner]);
						if (owner_kind != GrammarKind::Declarator &&
							owner_kind != GrammarKind::InitDeclarator)
						{
							break;
						}

						owner = nodes.parent[owner];
					}

					if (owner >= nodes.size() ||
						(static_cast<GrammarKind>(nodes.kind[owner]) !=
						GrammarKind::Declaration &&
						static_cast<GrammarKind>(nodes.kind[owner]) !=
						GrammarKind::DeclarationStatement))
					{
						break;
					}

					const bool typedef_declaration =
						owner < nodes.size() && RawText(nodes.first_token[owner]) == "typedef";
					Declare(RawText(first), typedef_declaration ? kNameType : kNameValue);
					break;
				}
				default:
					break;
				}
			}
		}

		void PopBlock()
		{
			m_block_names.resize(m_block_starts.back());
			m_block_starts.pop_back();
		}

		void RegisterPending()
		{
			const std::size_t size = m_tree.m_nodes_soa.size();
			if (m_registered_upto < size)
			{
				RegisterNodes(m_registered_upto, size);
			}

			m_registered_upto = size;
		}

		// Parameters of the function whose body is about to be parsed.
		void DeclareParameters(std::size_t function)
		{
			const auto& nodes      = m_tree.m_nodes_soa;
			const std::size_t size = nodes.size();
			for (std::size_t n = function + 1; n < size; ++n)
			{
				if (static_cast<GrammarKind>(nodes.kind[n]) != GrammarKind::ParameterDeclaration)
				{
					continue;
				}

				const std::uint32_t limit = nodes.first_token[n] + nodes.token_count[n];
				for (std::size_t m = n + 1; m < size && nodes.first_token[m] < limit; ++m)
				{
					if (static_cast<GrammarKind>(nodes.kind[m]) == GrammarKind::DeclaredName)
					{
						const auto head = SigOf(nodes.first_token[m]);
						if (IsIdentifierToken(head) && !Is(head + 1, "::"))
						{
							Declare(Text(head), kNameValue);
						}
					}
				}
			}
		}

		// `(begin, end)` read as a type-id whose head is certainly a type: a builtin
		// (`unsigned long`) or a name the file or its headers declare as a type, then
		// any `*`, `&`, `const`.
		std::size_t ReflectionTypeEnd(std::size_t begin, std::size_t end) const
		{
			auto pos = begin;
			while (pos < end && (Is(pos, "const") || Is(pos, "volatile")))
			{
				++pos;
			}

			if (Is(pos, "decltype") && Is(pos + 1, "(") && m_match[pos + 1] != Invalid &&
				m_match[pos + 1] < end)
			{
				pos = m_match[pos + 1] + 1;
			}
			else if (pos < end && IsBuiltinType(Text(pos)))
			{
				while (pos < end && (IsBuiltinType(Text(pos)) || Is(pos, "const") || Is(pos, "volatile")))
				{
					++pos;
				}
			}
			else
			{
				if (Is(pos, "::"))
				{
					++pos;
				}

				std::string_view last;
				while (pos < end && IsIdentifierToken(pos) && m_sig_tok[pos] == Tok::None)
				{
					last = Text(pos++);
					if (Is(pos, "<"))
					{
						const auto close = FindTemplateClose(pos, end);
						if (close == Invalid)
						{
							return begin;
						}

						pos = close + 1;
					}

					if (!Is(pos, "::"))
					{
						break;
					}

					++pos;
				}

				if (last.empty() || ClassOf(last) != kNameType)
				{
					return begin;
				}
			}

			while (pos < end)
			{
				if (Is(pos, "*") || Is(pos, "&") || Is(pos, "&&") || Is(pos, "const") || Is(pos, "volatile"))
				{
					++pos;
				}
				else if (Is(pos, "[") && m_match[pos] != Invalid && m_match[pos] < end)
				{
					pos = m_match[pos] + 1;
				}
				else
				{
					break;
				}
			}

			return pos;
		}

		bool IsCastTypeId(std::size_t begin, std::size_t end) const
		{
			std::size_t i = begin;
			const auto qualifiers = [&]()
			{
				while (i < end && (Is(i, "const") || Is(i, "volatile")))
				{
					++i;
				}
			};
			qualifiers();
			if (i >= end)
			{
				return false;
			}

			const auto builtin = [&](std::size_t at)
			{
				const auto text = Text(at);
				return IsBuiltinType(text) && text != "auto" && text != "decltype";
			};
			if (builtin(i))
			{
				while (i < end && (builtin(i) || Is(i, "const") || Is(i, "volatile")))
				{
					++i;
				}
			}
			else
			{
				if (Is(i, "typename") || Is(i, "struct") || Is(i, "class") || Is(i, "union") ||
					Is(i, "enum"))
				{
					++i;
				}

				if (Is(i, "::"))
				{
					++i;
				}

				std::string_view last;
				while (i < end && IsIdentifierToken(i) && m_sig_tok[i] == Tok::None)
				{
					last = Text(i);
					++i;
					if (i < end && Is(i, "<"))
					{
						const auto close = FindTemplateClose(i, end);
						if (close == Invalid)
						{
							return false;
						}

						i = close + 1;
					}

					if (i + 1 < end && Is(i, "::"))
					{
						++i;
						continue;
					}

					break;
				}

				if (last.empty())
				{
					return false;
				}

				// Most parenthesized expressions fail on shape alone: look the name up last.
				std::size_t tail = i;
				while (tail < end && (Is(tail, "*") || Is(tail, "&") || Is(tail, "&&") ||
					Is(tail, "const") || Is(tail, "volatile")))
				{
					++tail;
				}

				return tail == end && ClassOf(last) == kNameType;
			}

			qualifiers();
			while (i < end &&
				(Is(i, "*") || Is(i, "&") || Is(i, "&&") || Is(i, "const") || Is(i, "volatile")))
			{
				++i;
			}

			return i == end;
		}

		bool StartsCastOperand(std::size_t pos, std::size_t end) const
		{
			if (pos >= end)
			{
				return false;
			}

			const auto& token = m_tree.Tokens()[m_sig[pos]];
			switch (token.kind)
			{
			case TokenKind::Number:
			case TokenKind::StringLiteral:
			case TokenKind::CharacterLiteral:
			case TokenKind::RawStringLiteral:
				return true;
			case TokenKind::Identifier:
			{
				const auto text = Text(pos);
				return text != "and" && text != "or" && text != "xor" && text != "and_eq" &&
					text != "or_eq" && text != "xor_eq" && text != "not_eq" &&
					text != "bitand" && text != "bitor" && text != "const" &&
					text != "volatile" && text != "noexcept" && text != "override" &&
					text != "final" && text != "requires";
			}
			default:
				break;
			}

			const auto text = Text(pos);
			return text == "(" || text == "!" || text == "~" || text == "-" || text == "+" ||
				text == "*" || text == "&" || text == "++" || text == "--" || text == "::";
		}

		void BeginItem(std::size_t pos)
		{
			m_item_names_hash = m_names_hash;
			m_item_open       = true;
			m_item_first_sig  = pos;
			m_item_node_begin = m_tree.m_nodes_soa.size();
			m_item_diag_begin = m_tree.m_diagnostics.size();
		}

		// Closes the item opened at BeginItem: it ends before sig index `pos`.
		// `complete` is false when the scope bailed out instead of consuming it.
		void FinishItem(std::size_t pos, bool complete)
		{
			if (!m_item_open)
			{
				return;
			}

			m_item_open = false;
			TopLevelItem item {};
			item.node_begin  = static_cast<std::uint32_t>(m_item_node_begin);
			item.node_end    = static_cast<std::uint32_t>(m_tree.m_nodes_soa.size());
			item.diag_begin  = static_cast<std::uint32_t>(m_item_diag_begin);
			item.diag_end    = static_cast<std::uint32_t>(m_tree.m_diagnostics.size());
			item.sig_count   = static_cast<std::uint32_t>(pos - m_item_first_sig);
			item.names_hash  = m_item_names_hash;
			item.first_token = m_sig[m_item_first_sig];
			item.token_end   = pos > m_item_first_sig ? m_sig[pos - 1] + 1 : item.first_token;
			bool reusable =
				complete && pos > m_item_first_sig && item.node_end > item.node_begin &&
				!IsDirective(m_item_first_sig) && BracketsClosedWithin(m_item_first_sig, pos);
			// Error recovery may scan arbitrarily far ahead, so only items that parsed
			// cleanly and ended on `;` or `}` are known to depend on nothing beyond them.
			reusable = reusable && item.diag_end == item.diag_begin && pos > m_item_first_sig &&
				(Is(pos - 1, ";") || Is(pos - 1, "}"));
			for (auto n = item.node_begin; reusable && n < item.node_end; ++n)
			{
				const GrammarKind kind          = static_cast<GrammarKind>(m_tree.m_nodes_soa.kind[n]);
				const std::uint32_t first_token = m_tree.m_nodes_soa.first_token[n];
				const std::uint32_t token_count = m_tree.m_nodes_soa.token_count[n];
				const std::uint32_t parent      = m_tree.m_nodes_soa.parent[n];
				reusable = kind != GrammarKind::Error && kind != GrammarKind::ErrorExpression &&
					first_token >= item.first_token && first_token < item.token_end &&
					first_token + token_count <= item.token_end &&
					(parent == ParseTree::RootNode ||
					(parent >= item.node_begin && parent < item.node_end));
			}

			item.reusable = reusable;
			m_tree.m_items.push_back(item);
		}

		// Copies the matching item of the previous tree when the edit provably
		// cannot have changed how it parses; advances `pos` past it.
		bool TryReuseItem(std::size_t& pos, std::size_t end)
		{
			if (m_reuse == nullptr || m_reuse->previous == nullptr)
			{
				return false;
			}

			const ParseTree& prev     = *m_reuse->previous;
			const auto& items         = prev.m_items;
			const std::size_t edit    = m_reuse->offset;
			const std::size_t old_end = edit + m_reuse->old_length;
			const std::size_t new_end = edit + m_reuse->new_length;
			const std::ptrdiff_t shift = static_cast<std::ptrdiff_t>(m_reuse->new_length) -
				static_cast<std::ptrdiff_t>(m_reuse->old_length);
			const std::uint32_t token = m_sig[pos];
			const std::size_t offset  = m_tree.Tokens()[token].offset;
			bool after                = false;
			std::size_t old_offset    = offset;
			if (offset >= new_end)
			{
				after      = true;
				old_offset = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(offset) - shift);
			}
			else if (offset >= edit)
			{
				return false;
			}

			const auto found =
				std::lower_bound(items.begin(), items.end(), old_offset,
				[&prev](const TopLevelItem& item, std::size_t value)
				{
					return prev.Tokens()[item.first_token].offset < value;
				});
			if (found == items.end() || prev.Tokens()[found->first_token].offset != old_offset ||
				!found->reusable)
			{
				return false;
			}

			const TopLevelItem& item = *found;
			// Read under other known names, the same tokens may parse differently.
			if (item.names_hash != m_names_hash)
			{
				return false;
			}

			if (after)
			{
				if (old_offset < old_end)
				{
					return false;
				}
			}
			else
			{
				// The item must end before the edit, and so must the token after it:
				// the parser may peek one token past an item to decide where it ends.
				const auto& last = prev.Tokens()[item.token_end - 1];
				const auto next  = found + 1;
				if (static_cast<std::size_t>(last.offset) + last.length >= edit ||
					next == items.end() || prev.Tokens()[next->first_token].offset >= edit)
				{
					return false;
				}
			}

			const std::size_t token_count = item.token_end - item.first_token;
			const std::size_t after_sig   = pos + item.sig_count;
			if (after_sig > end || token + token_count > m_tree.Tokens().size() ||
				m_sig[after_sig - 1] != token +(item.token_end - 1 - item.first_token) ||
				(after_sig < m_sig.size() && m_sig[after_sig] < token + token_count) ||
				!BracketsClosedWithin(pos, after_sig))
			{
				return false;
			}

			const std::ptrdiff_t byte_shift = after ? shift : 0;
			const std::ptrdiff_t token_shift =
				static_cast<std::ptrdiff_t>(token) - static_cast<std::ptrdiff_t>(item.first_token);
			const auto& last_new = m_tree.Tokens()[token + token_count - 1];
			const auto& last_old = prev.Tokens()[item.token_end - 1];
			if (static_cast<std::ptrdiff_t>(last_new.offset) !=
				static_cast<std::ptrdiff_t>(last_old.offset) + byte_shift ||
				last_new.length != last_old.length)
			{
				return false;
			}

			const std::uint32_t node_base = static_cast<std::uint32_t>(m_tree.m_nodes_soa.size());
			auto& nodes                   = m_tree.m_nodes_soa;
			const auto& old_nodes         = prev.m_nodes_soa;
			const std::size_t node_count  = item.node_end - item.node_begin;

			m_tree.mMetrics.reusedNodes += node_count;
			// Copy unchanged columns in contiguous batches, then remap only the
			// version-dependent indices. One resize replaces five push_backs per node.
			nodes.resize(node_base + node_count);
			std::copy_n(old_nodes.kind.begin() + item.node_begin, node_count,
				nodes.kind.begin() + node_base);
			std::copy_n(old_nodes.token_count.begin() + item.node_begin, node_count,
				nodes.token_count.begin() + node_base);
			for (auto n = item.node_begin; n < item.node_end; ++n)
			{
				const std::uint32_t first_token = static_cast<std::uint32_t>(
					static_cast<std::ptrdiff_t>(prev.m_nodes_soa.first_token[n]) + token_shift);
				std::uint32_t parent = prev.m_nodes_soa.parent[n];
				if (parent != ParseTree::RootNode)
				{
					parent = parent - item.node_begin + node_base;
				}

				const std::uint32_t subtree_end =
					prev.m_nodes_soa.subtree_end[n] - item.node_begin + node_base;

				const auto target         = node_base + n - item.node_begin;
				nodes.first_token[target] = first_token;
				nodes.parent[target]      = parent;
				nodes.subtree_end[target] = subtree_end;
			}

			// The copied nodes declare what a fresh parse of them would have declared.
			RegisterNodes(node_base, m_tree.m_nodes_soa.size());
			m_registered_upto = m_tree.m_nodes_soa.size();

			const std::uint32_t diag_base = static_cast<std::uint32_t>(m_tree.m_diagnostics.size());
			for (auto d = item.diag_begin; d < item.diag_end; ++d)
			{
				GrammarDiagnostic diagnostic = prev.m_diagnostics[d];
				diagnostic.offset = static_cast<std::size_t>(
					static_cast<std::ptrdiff_t>(diagnostic.offset) + byte_shift);
				m_tree.m_diagnostics.push_back(std::move(diagnostic));
			}

			TopLevelItem copy    = item;
			copy.first_token     = token;
			copy.token_end       = static_cast<std::uint32_t>(token + token_count);
			copy.node_begin      = node_base;
			copy.node_end        = static_cast<std::uint32_t>(m_tree.m_nodes_soa.size());
			copy.diag_begin      = diag_base;
			copy.diag_end        = static_cast<std::uint32_t>(m_tree.m_diagnostics.size());
			copy.prev_item_index = static_cast<std::uint32_t>(found - items.begin());
			m_tree.m_items.push_back(copy);
			++m_tree.m_reused_items;
			pos = after_sig;
			return true;
		}

		// Whether a macro only decorates (memoized). Macros named in its body count when they
		// decorate too; a cycle or a deep chain counts as not decorating.
		bool IsDecorationDefinition(const MacroDef& macro, std::size_t offset, std::size_t depth)
		{
			constexpr std::size_t kMaxNestedMacros = 8;
			const auto[shape, inserted]            = m_decoration_shape.try_emplace(&macro, false);
			if (!inserted)
			{
				return shape->second;
			}

			if (macro.tokens.empty())
			{
				shape->second = true;
				return true;
			}

			if (depth >= kMaxNestedMacros)
			{
				return false;
			}

			bool decoration = IsDecorationText(
				macro.body,
				[&](std::string_view name)
				{
					const MacroDef* nested = m_resolver->Find(name, offset);
					return nested != nullptr && IsDecorationDefinition(*nested, offset, depth + 1);
				});
			if (!decoration && !macro.functionLike)
			{
				if (const auto table = m_resolver->TableAt(offset))
				{
					constexpr std::size_t kDecorationTokenLimit = 1024;
					const auto expanded = MacroExpander(*table, {kDecorationTokenLimit, kMaxNestedMacros})
					.Expand(macro.body, false, m_stop);
					if (!expanded.truncated && expanded.diagnostics.empty())
					{
						std::string text;
						for (const auto& token : expanded.tokens)
						{
							text.append(token.text);
							text.push_back(' ');
						}

						decoration = IsDecorationText(text, {});
					}
				}
			}

			m_decoration_shape[&macro] = decoration;
			return decoration;
		}

		// Last raw token of a decoration-only macro use starting at `index` (`EXPORT`,
		// `GTEST_LOCK_EXCLUDED_(mu)`), or Invalid. A function-like name that is not called is
		// not a use.
		std::size_t DecorationEnd(const ParseTree& tree, std::size_t index)
		{
			const auto& tokens = tree.Tokens();
			const Token& name  = tokens[index];
			const MacroDef* macro =
				m_resolver->Find(tree.m_source.substr(name.offset, name.length), name.offset);
			if (macro == nullptr)
			{
				return Invalid;
			}

			if (!IsDecorationDefinition(*macro, name.offset, 0))
			{
				return Invalid;
			}

			if (!macro->functionLike)
			{
				return index;
			}

			std::size_t open = index + 1;
			while (open < tokens.size() && (tokens[open].kind == TokenKind::Whitespace ||
				tokens[open].kind == TokenKind::LineComment ||
				tokens[open].kind == TokenKind::BlockComment))
			{
				++open;
			}

			if (open >= tokens.size() || tokens[open].tok != Tok::LParen)
			{
				return Invalid;
			}

			std::size_t level = 0;
			for (std::size_t k = open; k < tokens.size(); ++k)
			{
				if (tokens[k].tok == Tok::LParen)
				{
					++level;
				}
				else if (tokens[k].tok == Tok::RParen && --level == 0)
				{
					return k;
				}
			}

			return Invalid;
		}

		const MacroDef* MacroAtSig(std::size_t pos) const
		{
			if (m_resolver == nullptr || pos >= m_sig.size())
			{
				return nullptr;
			}

			const Token& token = m_tree.Tokens()[m_sig[pos]];
			if (token.kind != TokenKind::Identifier || token.tok != Tok::None)
			{
				return nullptr;
			}

			return m_resolver->Find(m_tree.m_source.substr(token.offset, token.length),
				token.offset);
		}

		// Expansion ends a declaration by itself (`...;` or `...}`), so nothing of the
		// surrounding source belongs to it.
		static bool ExpandsToWholeDeclarations(const MacroDef& macro)
		{
			if (macro.tokens.empty())
			{
				return false;
			}

			const Token& last           = macro.tokens.back().token;
			const std::string_view text = std::string_view(macro.body).substr(last.offset, last.length);
			return text == ";" || text == "}";
		}

		// Result of expanding one function-like invocation with the live table.
		enum class MacroExpansionShape : std::uint8_t
		{
			// No table to expand with; only body-text heuristics apply.
			NoTable,
			// Expansion failed, or the expansion is not whole statements:
			// the legacy parse applies.
			No,
			// The invocation expands to nothing (a disabled conditional macro).
			Empty,
			// The expansion ends in `;` or `}`: whole statements/declarations.
			Whole,
		};

		// Expands the invocation [pos, after) with the resolver's table. Nested
		// statement macros (Assimp's IMPL_STRUCT, Jolt's JPH_IF_ENABLE_ASSERTS)
		// reach whole statements only after nested expansion, which the raw body
		// text cannot show.
		// Whether an expansion tail cannot end a statement on its own: a
		// declaration/assignment prefix (`uint32 old = `), an opening bracket,
		// or an operator or keyword awaiting its operand.
		static bool IsIncompleteTail(std::string_view tail)
		{
			return tail == "=" || tail == "," || tail == "(" || tail == "[" || tail == "{" ||
				tail == "?" || tail == ":" || tail == "..." || tail == "return" ||
				tail == "co_return" || tail == "co_await" || tail == "." || tail == "->" ||
				tail == "::" || Precedence(tail) != 0;
		}

		MacroExpansionShape ExpansionShape(
			const MacroDef& macro,
			std::size_t pos,
			std::size_t after,
			bool* complete = nullptr)
		{
			if (!macro.functionLike || after <= pos + 1)
			{
				return MacroExpansionShape::No;
			}

			if (m_resolver == nullptr)
			{
				return MacroExpansionShape::NoTable;
			}

			const Token& first = m_tree.Tokens()[m_sig[pos]];
			const Token& last  = m_tree.Tokens()[m_sig[after - 1]];
			if (last.offset < first.offset)
			{
				return MacroExpansionShape::No;
			}

			const auto table = m_resolver->TableAt(first.offset);
			if (!table)
			{
				return MacroExpansionShape::NoTable;
			}

			const std::string_view invocation = m_tree.m_source.substr(
				first.offset, last.offset + last.length - first.offset);
			constexpr std::size_t kStatementMacroTokenLimit = 1024;
			constexpr std::size_t kStatementMacroDepth      = 8;
			const auto expanded = MacroExpander(
				*table, {kStatementMacroTokenLimit, kStatementMacroDepth})
			.Expand(invocation, false, m_stop);
			if (expanded.truncated ||!expanded.diagnostics.empty())
			{
				return MacroExpansionShape::No;
			}

			bool seen = false;
			std::string_view tail;
			for (const auto& token : expanded.tokens)
			{
				if (token.kind == TokenKind::Whitespace || token.kind == TokenKind::LineComment ||
					token.kind == TokenKind::BlockComment)
				{
					continue;
				}

				seen = true;
				tail = token.text;
			}

			if (!seen)
			{
				return MacroExpansionShape::Empty;
			}

			if (complete != nullptr)
			{
				*complete = !IsIncompleteTail(tail);
			}

			return (tail == ";" || tail == "}") ? MacroExpansionShape::Whole
			: MacroExpansionShape::No;
		}

		// `NAME(args)` of a macro, then `;`, a `{ body }` that completes the expansion, or
		// nothing when the expansion is whole declarations. Returns the position after the
		// invocation, or Invalid when this is not one (the legacy parse then applies).
		std::size_t TryMacroInvocation(
			std::size_t pos,
			std::size_t end,
			std::size_t parent,
			bool blockOnly)
		{
			const MacroDef* macro = MacroAtSig(pos);
			if (macro == nullptr)
			{
				return Invalid;
			}

			auto after = pos + 1;
			if (macro->functionLike)
			{
				if (!Is(pos + 1, "(") || m_match[pos + 1] == Invalid || m_match[pos + 1] <= pos + 1 ||
					m_match[pos + 1] >= end)
				{
					return Invalid;
				}

				after = m_match[pos + 1] + 1;
			}
			else if (blockOnly ||!ExpandsToWholeDeclarations(*macro))
			{
				return Invalid;
			}

			if (after < end && Is(after, "{") && m_match[after] != Invalid &&
				m_match[after] > after && m_match[after] < end && macro->functionLike)
			{
				const auto node = Add(GrammarKind::MacroInvocation, pos, after, parent);
				auto body       = after;
				ParseCompound(body, end, node);
				if (!blockOnly && body < end && Is(body, ";"))
				{
					++body;
				}

				SetNodeRange(node, pos, body);
				return body;
			}

			if (blockOnly)
			{
				if (macro->functionLike)
				{
					const auto close      = after - 1;
					const bool forwarding = macro->body == "__VA_ARGS__";
					bool complete         = false;
					if (forwarding && close > pos + 2)
					{
						complete = !IsIncompleteTail(Text(close - 1));
					}

					const auto shape = forwarding
					? ExpansionShape(*macro, pos, after, &complete)
					: ExpansionShape(*macro, pos, after);
					if (forwarding && (shape == MacroExpansionShape::NoTable ||
						shape == MacroExpansionShape::No))
					{
						if (!complete)
						{
							// A declaration/assignment prefix (`JPH_IF_ENABLE_ASSERTS(uint32 old = ) ...`):
							// the statement continues past the invocation in ways
							// the opaque parse cannot splice; the legacy parse
							// applies, as before.
							return Invalid;
						}

						// The expansion is not whole statements by itself. It either
						// relies on the following `;` (`JPH_IF_ENABLE_ASSERTS(x.Check(1, 2));`)
						// or is missing one (`FORWARD(value = 1) after = 3;`).
						if (Is(after, ";"))
						{
							const auto node = Add(GrammarKind::MacroInvocation, pos, after + 1, parent);
							auto cursor     = pos + 2;
							while (cursor < close)
							{
								const auto semi = FindSemicolon(cursor, close);
								if (semi >= close)
								{
									break;
								}

								const auto previous = cursor;
								ParseStatement(cursor, semi + 1, node);
								if (cursor <= previous)
								{
									cursor = semi + 1;
								}
							}

							if (cursor < close)
							{
								ParseExpression(cursor, close, node);
							}

							return after + 1;
						}

						if (after < end &&
							(Is(after, ".") || Is(after, "->") || Is(after, "(") || Is(after, "[") ||
							Is(after, "::") || Is(after, ",") || Precedence(Text(after)) != 0 ||
							(IsIdentifierToken(after) && after + 1 < end &&
							(Is(after + 1, ".") || Is(after + 1, "->") || Is(after + 1, "(") ||
							Is(after + 1, "[")))))
						{
							// The follower continues the expanded expression
							// (`MACRO(x)(y)`, `MACRO(x).member`); the legacy parse applies.
							return Invalid;
						}

						// No terminator: parse the arguments as statements so the
						// missing `;` is reported where the compiler reports it.
						const auto node = Add(GrammarKind::MacroInvocation, pos, after, parent);
						auto statement  = pos + 2;
						while (statement < close)
						{
							const auto previous = statement;
							ParseStatement(statement, close, node);
							if (statement <= previous)
							{
								break;
							}
						}

						return after;
					}

					switch (shape)
					{
					case MacroExpansionShape::Empty:
						Add(GrammarKind::MacroInvocation, pos, after, parent);
						return after;
					case MacroExpansionShape::Whole:
						if (macro->body == "__VA_ARGS__")
						{
							// Pure forwarding with complete statements inside
							// (`JPH_IF_ENABLE_ASSERTS(x = 1;)` when asserts are
							// on): the arguments are real statements, so parse
							// them instead of hiding them inside the invocation.
							// Anything else (a call relying on the outer `;`)
							// would not expand whole and never reaches here.
							const auto node          = Add(GrammarKind::MacroInvocation, pos, after, parent);
							auto statement           = pos + 2;
							const auto argumentClose = after - 1;
							while (statement < argumentClose)
							{
								const auto previous = statement;
								ParseStatement(statement, argumentClose, node);
								if (statement <= previous)
								{
									break;
								}
							}

							return after;
						}

						Add(GrammarKind::MacroInvocation, pos, after, parent);
						return after;
					case MacroExpansionShape::NoTable:
					case MacroExpansionShape::No:
						break;
					}
				}

				if (ExpandsToWholeDeclarations(*macro))
				{
					if (Is(after, ";"))
					{
						++after;
					}

					Add(GrammarKind::MacroInvocation, pos, after, parent);
					return after;
				}

				return Invalid;
			}

			if (after < end && Is(after, ";"))
			{
				Add(GrammarKind::MacroInvocation, pos, after + 1, parent);
				return after + 1;
			}

			if (after < end && (Is(after, "->") || Is(after, ".")))
			{
				const auto semi = FindSemicolon(after, end);
				if (semi < end)
				{
					Add(GrammarKind::MacroInvocation, pos, semi + 1, parent);
					return semi + 1;
				}

				return Invalid;
			}

			const auto namespaceShape =
				macro->functionLike ? ExpansionShape(*macro, pos, after) : MacroExpansionShape::No;
			if (namespaceShape == MacroExpansionShape::Empty ||
				namespaceShape == MacroExpansionShape::Whole)
			{
				// A call that expands to nothing or to whole declarations
				// (Assimp's IMPL_STRUCT chains): consume it opaquely instead of
				// parsing the invocation as an expression statement.
				Add(GrammarKind::MacroInvocation, pos, after, parent);
				return after;
			}

			if (ExpandsToWholeDeclarations(*macro) || after >= end)
			{
				Add(GrammarKind::MacroInvocation, pos, after, parent);
				return after;
			}

			return Invalid;
		}

		// Whether a declaration in [begin, limit) has a parameter list: a parenthesis that is not
		// inside `<...>` (`std::array<int, f(1)> k = {1};`) and comes before the declarator's `=`
		// (`T& operator=(...)` aside), where parentheses are initializer syntax.
		std::size_t FindConstructorBody(std::size_t colon, std::size_t end) const
		{
			auto pos = colon + 1;
			while (pos < end)
			{
				while (pos < end && !Is(pos, "(") && !Is(pos, "{") && !Is(pos, ";"))
				{
					if (Is(pos, "<"))
					{
						const auto close = FindTemplateClose(pos, end);
						if (close != Invalid)
						{
							pos = close + 1;
							continue;
						}
					}

					++pos;
				}

				if (pos >= end || Is(pos, ";") || m_match[pos] == Invalid || m_match[pos] >= end)
				{
					return end;
				}

				pos = m_match[pos] + 1;
				if (Is(pos, "..."))
				{
					++pos;
				}

				if (!Is(pos, ","))
				{
					return Is(pos, "{") ? pos : end;
				}

				++pos;
			}

			return end;
		}

		void AddConstructorInitializers(std::size_t begin, std::size_t end, std::size_t parent)
		{
			for (auto pos = begin; pos < end;)
			{
				const auto next = FindComma(pos, end);
				auto open       = pos;
				while (open < next && !Is(open, "(") && !Is(open, "{"))
				{
					++open;
				}

				const auto initializer = Add(GrammarKind::InitDeclarator, pos, next, parent);
				if (open < next && m_match[open] != Invalid && m_match[open] < next)
				{
					const auto close = m_match[open];
					for (auto arg = open + 1; arg < close;)
					{
						const auto comma = FindComma(arg, close);
						ParseExpression(arg, comma, initializer);
						arg = comma + 1;
					}
				}

				pos = next + 1;
			}
		}

		bool HasParameterList(std::size_t begin, std::size_t limit)
		{
			for (auto i = begin; i < limit; ++i)
			{
				if (Is(i, "[") && m_match[i] != Invalid && m_match[i] < limit)
				{
					i = m_match[i];
					continue;
				}

				if (IsAlignasStart(i, limit) || IsAttributeStart(i, limit))
				{
					const auto close = IsAlignasStart(i, limit) ? m_match[i + 1] : m_match[i];
					if (close != Invalid && close < limit)
					{
						i = close;
						continue;
					}
				}

				if (Is(i, "<") && i > begin && IsIdentifierToken(i - 1))
				{
					const auto close = FindTemplateClose(i, limit);
					if (close != Invalid)
					{
						i = close;
						continue;
					}
				}

				if (Is(i, "=") && !(i > begin && Is(i - 1, "operator")))
				{
					return false;
				}

				if (Is(i, "(") && m_match[i] != Invalid && m_match[i] < limit)
				{
					return true;
				}
			}

			return false;
		}

		// The only token of `template <X>` when it is a complete, unnamed parameter:
		// `typename`, `class`, a built-in type (`template <int>`, `template <auto>`) or a C
		// integer typedef (`size_t`, `uint32_t`), which are declared by headers this parse
		// does not read. Any other name is a type parameter written without `typename`.
		static bool IsUnnamedParameterHead(std::string_view text)
		{
			return text == "typename" || text == "class" || IsBuiltinType(text) ||
				text == "auto" ||(text.size() > 2 && text.ends_with("_t"));
		}

		void ParseScope(std::size_t begin, std::size_t end, std::size_t parent, bool member_scope)
		{
			if (mGrammarDepth >= kMaxGrammarDepth && begin < end)
			{
				Add(GrammarKind::Error, begin, end, parent);
				m_tree.m_diagnostics.push_back(
					{m_tree.Tokens()[m_sig[begin]].offset, "maximum grammar nesting exceeded"});
				return;
			}

			const DepthGuard depth(mGrammarDepth);
			const bool top_level = parent == ParseTree::RootNode;
			auto pos             = begin;
			while (pos < end)
			{
				if (m_tree.m_cancelled || m_stop.stop_requested())
				{
					m_tree.m_cancelled = true;
					return;
				}

				RegisterPending();
				if (top_level)
				{
					FinishItem(pos, true);
					if (TryReuseItem(pos, end))
					{
						continue;
					}

					BeginItem(pos);
				}

				if (!member_scope && Is(pos, "export") && !IsModuleUnitHead(pos + 1, end))
				{
					bool grouped    = false;
					const auto next = ParseExport(pos, end, parent, grouped);
					pos             = next;
					if (grouped)
					{
						continue;
					}

					if (pos >= end)
					{
						break;
					}
				}

				const auto start = pos;
				if (IsDirective(pos))
				{
					pos = SkipDirective(pos, end, parent);
					continue;
				}

				// `public:` / `private:` / `protected:` is a label, not a
				// declaration: parsed as one it would swallow the next member
				// as a bit-field width and hide it from navigation/completion.
				if (member_scope && pos + 1 < end && Is(pos + 1, ":") &&
					(Is(pos, "public") || Is(pos, "private") || Is(pos, "protected")))
				{
					Add(GrammarKind::AccessSpecifier, pos, pos + kTwo, parent);
					pos += kTwo;
					continue;
				}

				if (m_resolver != nullptr)
				{
					const auto next = TryMacroInvocation(pos, end, parent, false);
					if (next != Invalid)
					{
						pos = next;
						continue;
					}
				}

				auto exported_head = pos;
				if (Is(exported_head, "export"))
				{
					++exported_head;
				}

				if (IsModuleUnitHead(exported_head, end))
				{
					const auto semi = FindSemicolon(pos, end);
					if (semi < end)
					{
						const auto kind = Is(exported_head, "module")
						? GrammarKind::ModuleDeclaration
						: GrammarKind::ImportDeclaration;
						Add(kind, pos, semi + 1, parent);
						pos = semi + 1;
						continue;
					}
				}

				const auto instantiation_head =
					Is(pos, "extern") && Is(pos + 1, "template") ? pos + 1 : pos;
				if (Is(instantiation_head, "template") &&
					!Is(instantiation_head + 1, "<"))
				{
					const auto semi = FindSemicolon(instantiation_head, end);
					if (semi < end)
					{
						Add(GrammarKind::Declaration, pos, semi + 1, parent);
						pos = semi + 1;
						continue;
					}
				}

				auto declaration_start = pos;
				if (Is(declaration_start, "export") &&
					Is(declaration_start + 1, "template"))
				{
					++declaration_start;
				}

				const bool is_template = Is(declaration_start, "template") &&
					Is(declaration_start + 1, "<");
				bool malformed_template_head         = false;
				std::size_t undeclared_template_name = Invalid;
				while (Is(declaration_start, "template") &&
					Is(declaration_start + 1, "<"))
				{
					const auto open           = declaration_start + 1;
					std::size_t templateDepth = 1;
					auto angle                = open + 1;
					for (; angle < end; ++angle)
					{
						if ((Is(angle, "(") || Is(angle, "[") || Is(angle, "{")) &&
							m_match[angle] != Invalid && m_match[angle] > angle)
						{
							angle = m_match[angle];
							continue;
						}

						if (Is(angle, "<"))
						{
							++templateDepth;
						}
						else if (Is(angle, ">"))
						{
							if (--templateDepth == 0)
							{
								++angle;
								break;
							}
						}
						else if (Is(angle, ">>"))
						{
							templateDepth = templateDepth > 1 ? templateDepth - kTwo : 0;
							if (templateDepth == 0)
							{
								++angle;
								break;
							}
						}
					}

					if (templateDepth != 0)
					{
						m_tree.m_diagnostics.push_back(
							{m_tree.Tokens()[m_sig[open]].offset,
								"expected '>' to close template parameter list"});
						const auto semi     = FindSemicolon(pos, end);
						const auto recovery = semi < end ? semi + 1 : end;
						Add(GrammarKind::Error, pos, recovery, parent);
						pos                     = recovery;
						malformed_template_head = true;
						break;
					}

					if (angle == open + 3 &&
						m_tree.Tokens()[m_sig[open + 1]].kind == TokenKind::Identifier &&
						!IsUnnamedParameterHead(Text(open + 1)))
					{
						undeclared_template_name = m_sig[open + 1];
					}

					declaration_start = angle;
					while (declaration_start < end && IsDirective(declaration_start))
					{
						declaration_start = SkipDirective(declaration_start, end, parent);
					}
				}

				if (malformed_template_head)
				{
					if (pos >= end)
					{
						break;
					}

					continue;
				}

				if (undeclared_template_name != Invalid)
				{
					const auto& token = m_tree.Tokens()[undeclared_template_name];
					const auto name   = m_tree.Text(token);
					m_tree.m_diagnostics.push_back(
						{token.offset, "'" + std::string(name) + "' has not been declared"});
				}

				if (ParseConstevalBlock(pos, end, parent))
				{
					continue;
				}

				if (Is(pos, "static_assert"))
				{
					const auto next = ParseStaticAssert(pos, end, parent);
					if (next != pos)
					{
						pos = next;
						continue;
					}
				}

				if (is_template && declaration_start >= end)
				{
					if (undeclared_template_name == Invalid)
					{
						m_tree.m_diagnostics.push_back(
							{m_tree.Tokens()[m_sig[start]].offset,
								"expected declaration after template parameter list"});
					}

					Add(GrammarKind::Error, start, end, parent);
					break;
				}

				std::size_t leading_req     = Invalid;
				std::size_t leading_req_end = Invalid;
				if (Is(declaration_start, "requires") &&
					!IsRequiresExpressionAt(declaration_start, end))
				{
					const auto split = FindLeadingRequiresSplit(declaration_start, end);
					if (split != Invalid && split > declaration_start)
					{
						leading_req       = declaration_start;
						leading_req_end   = split;
						declaration_start = split;
					}
				}

				// Check for language linkage specification: extern "C" { ... } or extern "C++" {
				// ... }
				bool language_linkage = false;
				if (Is(declaration_start, "extern") && declaration_start + 1 < end)
				{
					const auto next = declaration_start + 1;
					if (m_tree.Tokens()[m_sig[next]].kind == TokenKind::StringLiteral)
					{
						// extern "C" or extern "C++" etc.
						if (next + 1 < end && Is(next + 1, "{"))
						{
							language_linkage = true;
						}
					}
				}

				const bool namespace_decl =
					Is(declaration_start, "namespace") ||
					(Is(declaration_start, "inline") && declaration_start + 1 < end &&
					Is(declaration_start + 1, "namespace"));
				const auto recordStart = Is(declaration_start,
					"typedef") ? declaration_start + 1 : declaration_start;
				const bool record_decl =
					Is(recordStart, "class") || Is(recordStart, "struct") ||
					Is(recordStart, "union") || Is(recordStart, "enum");
				std::size_t brace            = end;
				std::size_t constructorColon = Invalid;
				for (auto i = declaration_start; i < end;)
				{
					if (IsDirective(i))
					{
						i = SkipDirective(i, end, parent);
						continue;
					}

					if (!namespace_decl && !record_decl && Is(i, ":") &&
						HasParameterList(declaration_start, i))
					{
						constructorColon = i;
						brace            = FindConstructorBody(i, end);
						if (brace == end)
						{
							m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[i]].offset,
									"expected definition body after constructor initializers"});
						}

						break;
					}

					if (IsRequiresExpressionAt(i, end))
					{
						const auto after = ConstraintPrimaryExtent(i, end);
						if (after > i && after <= end)
						{
							i = after;
							continue;
						}
					}

					if (Is(i, ";"))
					{
						break;
					}

					if (Is(i, "{"))
					{
						brace = i;
						break;
					}

					if ((Is(i, "(") || Is(i, "[")) && m_match[i] != Invalid && m_match[i] > i)
					{
						i = m_match[i] + 1;
					}
					else
					{
						++i;
					}
				}

				if (Is(declaration_start, "concept"))
				{
					const auto semi = FindSemicolon(declaration_start, end);
					if (semi < end)
					{
						const auto item_parent =
							is_template
						? Add(GrammarKind::TemplateDeclaration, start, semi + 1, parent)
						: parent;
						if (leading_req != Invalid)
						{
							ParseRequiresConstraint(leading_req, leading_req_end, item_parent);
						}

						const auto concept_node = Add(GrammarKind::ConceptDefinition,
							declaration_start, semi + 1, item_parent);
						for (auto i = declaration_start + 1; i < semi; ++i)
							if (Is(i, "="))
						{
							ParseExpression(i + 1, semi, concept_node);
							break;
						}

						pos = semi + 1;
						continue;
					}
				}

				if (brace < end)
				{
					const bool closed              = m_match[brace] != Invalid;
					const auto close               = closed ? m_match[brace] : end;
					const bool has_function_parens = HasParameterList(declaration_start, brace);

					const bool function_body =
						has_function_parens && !namespace_decl && !record_decl;
					if (!namespace_decl && !record_decl && !function_body && !language_linkage)
					{
						const auto semi = FindSemicolon(brace +(closed ? 1 : 0), end);
						if (semi < end)
						{
							const auto wrapper =
								is_template
							? Add(GrammarKind::TemplateDeclaration, start, semi + 1, parent)
							: parent;
							if (leading_req != Invalid)
							{
								ParseRequiresConstraint(leading_req, leading_req_end, wrapper);
							}

							const auto declaration =
								Add(GrammarKind::Declaration, declaration_start, semi + 1, wrapper);
							AddDeclarationDetails(declaration_start, semi, declaration);
							pos = semi + 1;
							continue;
						}
					}

					const auto node_kind =
						language_linkage ? GrammarKind::LanguageLinkageSpec
					: namespace_decl ? GrammarKind::NamespaceDefinition
					: record_decl ? GrammarKind::RecordDefinition
					: function_body ? GrammarKind::FunctionDefinition
					: GrammarKind::Error;
					const auto item_end = closed ? close + 1 : close;
					const auto item_parent =
						is_template ? Add(GrammarKind::TemplateDeclaration, start, item_end, parent)
					: parent;
					if (leading_req != Invalid && node_kind != GrammarKind::NamespaceDefinition)
					{
						ParseRequiresConstraint(leading_req, leading_req_end, item_parent);
					}

					const auto node = Add(node_kind, record_decl ? recordStart : declaration_start, item_end,
						item_parent);
					if (node_kind == GrammarKind::FunctionDefinition)
					{
						// Full declarator parsing: return type, declarator with FunctionSuffix
						// (parameters, noexcept, trailing return, requires-clause).
						AddTypeAndDeclarator(declaration_start,
							constructorColon == Invalid ? brace : constructorColon, node);
						if (constructorColon != Invalid)
						{
							AddConstructorInitializers(constructorColon + 1, brace, node);
						}
					}

					if (node_kind == GrammarKind::LanguageLinkageSpec)
					{
						// Parse the contents of the language linkage specification (like a
						// namespace)
						ParseScope(brace + 1, close, node, false);

						if (!closed)
						{
							m_tree.m_diagnostics.push_back(
								{m_tree.Tokens()[m_sig[brace]].offset,
									"expected '}' to close language linkage specification"});
						}
					}
					else if (node_kind == GrammarKind::NamespaceDefinition ||
						node_kind == GrammarKind::RecordDefinition)
					{
						if (node_kind == GrammarKind::RecordDefinition &&
							Is(recordStart, "enum"))
						{
							ParseEnumerators(brace + 1, close, node);
						}
						else
						{
							ParseScope(brace + 1, close, node,
								node_kind == GrammarKind::RecordDefinition);
						}

						if (!closed)
						{
							m_tree.m_diagnostics.push_back({m_tree.Tokens()[m_sig[brace]].offset,
									"expected '}' to close definition"});
						}
					}
					else if (node_kind == GrammarKind::FunctionDefinition)
					{
						auto body = brace;
						ParseCompound(body, closed ? close + 1 : close, node);
					}

					pos = closed ? close + 1 : end;
					if (record_decl && recordStart != declaration_start && closed)
					{
						const auto semi = FindSemicolon(pos, end);
						if (semi < end)
						{
							const auto alias = Add(GrammarKind::Declaration, declaration_start, semi + 1, item_parent);
							Add(GrammarKind::TypeSpecifier, recordStart, brace, alias);
							ParseSingleDeclarator(pos, semi, alias);
							pos = semi;
						}
					}

					if (Is(pos, ";"))
					{
						++pos;
					}

					continue;
				}

				const auto semi = FindSemicolon(pos, end);
				if (semi < end)
				{
					const auto item_parent =
						is_template ? Add(GrammarKind::TemplateDeclaration, start, semi + 1, parent)
					: parent;
					if (leading_req != Invalid)
					{
						ParseRequiresConstraint(leading_req, leading_req_end, item_parent);
					}

					// A parenthesis inside an alias (`using A = X<sizeof(T)>::type;`) is part
					// of a type, never a parameter list.
					const bool function_declaration =
						!Is(declaration_start, "using") && HasParameterList(declaration_start, semi);

					if (function_declaration)
					{
						const auto function = Add(GrammarKind::FunctionDeclaration,
							declaration_start, semi + 1, item_parent);
						const auto consumed =
							AddTypeAndDeclarator(declaration_start, semi, function);
						// The declarator parse stopped short of the `;` while a new
						// declaration clearly begins: the function lost its `;`.
						if (consumed > declaration_start && consumed < semi &&
							LooksLikeDeclarationStart(consumed, semi))
						{
							m_tree.m_diagnostics.push_back(
								{m_tree.Tokens()[m_sig[consumed]].offset,
									std::string("expected ';' before '") +
									std::string(Text(consumed)) + "'"});
						}
					}
					else
					{
						const auto declaration_kind =
							Is(declaration_start, "concept") ? GrammarKind::ConceptDefinition
						: Is(declaration_start, "using") ? GrammarKind::UsingDeclaration
						: GrammarKind::Declaration;
						const auto declaration =
							Add(declaration_kind, declaration_start, semi + 1, item_parent);
						if (declaration_kind == GrammarKind::ConceptDefinition)
						{
							for (auto i = declaration_start + 1; i < semi; ++i)
								if (Is(i, "="))
							{
								ParseExpression(i + 1, semi, declaration);
								break;
							}
						}
						else if (declaration_kind != GrammarKind::UsingDeclaration)
						{
							AddDeclarationDetails(declaration_start, semi, declaration);
						}
						else
						{
							for (auto i = declaration_start + 1; i < semi; ++i)
							{
								auto operand = i + 1;
								if (Is(operand, "template") || Is(operand, "typename"))
								{
									++operand;
								}

								if (Is(i, "=") && Is(operand, "[") && Is(operand + 1, ":"))
								{
									ParseExpression(i + 1, semi, declaration);
									break;
								}
							}
						}
					}

					pos = semi + 1;
					continue;
				}

				m_tree.m_diagnostics.push_back(
					{m_tree.Tokens()[m_sig[start]].offset,
						"expected ';' or definition body before end of scope"});
				Add(GrammarKind::Error, start, end, parent);
				break;
			}

			RegisterPending();
			if (top_level)
			{
				FinishItem(pos, pos >= end);
			}
		}
	};

	namespace detail
	{

		void ParseWithGrammar(
			ParseTree& tree,
			const PreprocessorResult& preprocessing,
			std::stop_token stop,
			const Preprocessor::MacroMap* macros,
			const ParseReuse* reuse,
			const TypeNameOracle* type_names,
			const MacroResolver* resolver)
		{
			GrammarParser parser(
				tree,
				preprocessing,
				std::move(stop),
				macros,
				reuse,
				type_names,
				resolver);
			parser.Run();
		}

	} // namespace detail

} // namespace heimdall
