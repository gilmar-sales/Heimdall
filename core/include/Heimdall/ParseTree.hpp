#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <Heimdall/CppStandard.hpp>
#include <Heimdall/Lexer.hpp>
#include <Heimdall/MacroResolver.hpp>
#include <Heimdall/Preprocessor.hpp>
#include <Heimdall/TypeNames.hpp>

namespace heimdall
{

	enum class GrammarKind : std::uint8_t
	{
		TranslationUnit,
		PreprocessorDirective,
		Declaration,
		ParameterDeclaration,
		InitDeclarator,
		FunctionDefinition,
		FunctionDeclaration,
		NamespaceDefinition,
		RecordDefinition,
		Enumerator,
		CompoundStatement,
		DeclarationStatement,
		ExpressionStatement,
		ReturnStatement,
		IfStatement,
		LoopStatement,
		SwitchStatement,
		JumpStatement,
		EmptyStatement,
		IdentifierExpression,
		LiteralExpression,
		ParenthesizedExpression,
		UnaryExpression,
		BinaryExpression,
		ConditionalExpression,
		CallExpression,
		SubscriptExpression,
		MemberExpression,
		LambdaExpression,
		CaseLabel,
		LabelStatement,
		TryStatement,
		DoStatement,
		TemplateDeclaration,
		TemplateArgument,
		TemplateIdExpression,
		TypeSpecifier,
		Declarator,
		DeclaredName,
		PointerOperator,
		NestedNameSpecifier,
		ArraySuffix,
		FunctionSuffix,
		TrailingReturnType,
		NoexceptSpecifier,
		AttributeSpecifier,
		BitfieldSuffix,
		ModuleDeclaration,
		ImportDeclaration,
		/// `export` keyword alone (the exported declaration is the next sibling) or
		/// `export { ... }`, whose children are the exported declarations.
		ExportDeclaration,
		UsingDeclaration,
		ConceptDefinition,
		RequiresClause,
		RequiresExpression,
		Requirement,
		ErrorExpression,
		Error,
		AccessSpecifier,
		LanguageLinkageSpec,
		// `(T) operand`: child 0 is the TypeSpecifier inside the parentheses, child 1
		// the operand. Only produced when `T` is certainly a type (see TypeNameOracle).
		CastExpression,
		StaticAssertDeclaration,
		SpliceExpression,
		// `NAME(args)` of a function-like macro, or an object-like macro that expands to whole
		// declarations, at the start of a declaration or statement. A trailing `;` is part of
		// the node; a `{ ... }` that completes the expansion (`TEST(a, b) { ... }`) is a
		// CompoundStatement child. Arguments are not parsed.
		MacroInvocation,
		/// An immediate compound statement introduced by consteval.
		ConstevalBlock,
		/// An unevaluated decltype operand, distinct from decltype(auto).
		DecltypeSpecifier
	};

	// Classification of one `...;` inside a `requires { ... }` body, by first
	// token: `{` is compound, `typename` is type, `requires` is nested
	// (a requirement starting with `requires` is always nested), anything
	// else is simple. See ParseTree::RequirementKindOf.
	enum class RequirementKind : std::uint8_t
	{
		Simple,
		Type,
		Compound,
		Nested
	};

	// SoA layout: hot columns split for cache-friendly filtering
	// kind[u8] + first_token[u32] are the hottest; token_count/parent/subtree_end less so
	struct GrammarNodeSoA
	{
		std::vector<std::uint8_t> kind;         // GrammarKind as u8
		std::vector<std::uint32_t> first_token; // first token index
		std::vector<std::uint32_t> token_count; // token count
		std::vector<std::uint32_t> parent;      // parent node index
		std::vector<std::uint32_t> subtree_end; // exclusive end of subtree (pre-order)

		// Convenience: total node count
		std::size_t size() const noexcept
		{
			return kind.size();
		}

		void reserve(std::size_t n)
		{
			kind.reserve(n);
			first_token.reserve(n);
			token_count.reserve(n);
			parent.reserve(n);
			subtree_end.reserve(n);
		}

		// Resize all columns together
		void resize(std::size_t n)
		{
			kind.resize(n);
			first_token.resize(n);
			token_count.resize(n);
			parent.resize(n);
			subtree_end.resize(n);
		}

		// Push a new node (all columns must be provided)
		void push_back(
			std::uint8_t k,
			std::uint32_t ft,
			std::uint32_t tc,
			std::uint32_t p,
			std::uint32_t se)
		{
			kind.push_back(k);
			first_token.push_back(ft);
			token_count.push_back(tc);
			parent.push_back(p);
			subtree_end.push_back(se);
		}

		bool empty() const noexcept
		{
			return kind.empty();
		}

		// Single-column accessors: touch only the column asked for, so a parent
		// walk or kind filter never loads the other four.
		GrammarKind Kind(std::size_t i) const noexcept
		{
			return static_cast<GrammarKind>(kind[i]);
		}

		std::uint32_t FirstToken(std::size_t i) const noexcept
		{
			return first_token[i];
		}

		std::uint32_t TokenCount(std::size_t i) const noexcept
		{
			return token_count[i];
		}

		std::uint32_t Parent(std::size_t i) const noexcept
		{
			return parent[i];
		}

		std::uint32_t SubtreeEnd(std::size_t i) const noexcept
		{
			return subtree_end[i];
		}

		// Accessors for compatibility with existing code
		struct View
		{
			const GrammarNodeSoA& soa;
			std::size_t index;

			GrammarKind GetKind() const noexcept
			{
				return static_cast<GrammarKind>(soa.kind[index]);
			}

			std::uint32_t GetFirstToken() const noexcept
			{
				return soa.first_token[index];
			}

			std::uint32_t GetTokenCount() const noexcept
			{
				return soa.token_count[index];
			}

			std::uint32_t GetParent() const noexcept
			{
				return soa.parent[index];
			}

			std::uint32_t GetSubtreeEnd() const noexcept
			{
				return soa.subtree_end[index];
			}
		};

		View operator[](std::size_t i) const noexcept
		{
			return {*this, i};
		}
	};

	/// Severity assigned to a parser diagnostic.
	enum class GrammarDiagnosticSeverity : std::uint8_t
	{
		Error,
		Warning
	};

	/// A diagnostic emitted while parsing the translation unit.
	struct GrammarDiagnostic
	{
		std::size_t offset;  ///< Byte offset in the source document.
		std::string message; ///< Human-readable diagnostic text.
		GrammarDiagnosticSeverity severity = GrammarDiagnosticSeverity::Error;
		std::string code                   = "syntax/parse-error"; ///< Stable machine-readable code.
	};

	struct ParserOptions
	{
		CppStandard standard = CppStandard::Cpp20;
		Preprocessor::MacroMap predefined_macros;
		std::shared_ptr<const Preprocessor::MacroMap> shared_macros;
		// Type names declared by the headers the file includes; may be null.
		std::shared_ptr<const TypeNameOracle> type_names;
		// Resolves macros of the whole translation unit (headers, -D, builtins), function-like
		// ones included; may be null, and then only `Macros()` and the file's own #defines count.
		std::shared_ptr<const MacroResolver> macro_resolver;
		/// Enables GCC's `-Wdangling-else` warning; disabled unless requested.
		bool warnDanglingElse              = false;
		bool warnParentheses               = false;
		bool warnLogicalNotParentheses     = false;
		bool warnLogicalOp                 = false;
		bool warnSwitchDefault             = false;
		bool warnSwitch                    = false;
		bool warnSwitchEnum                = false;
		bool errorSwitch                   = false;
		bool errorSwitchEnum               = false;
		bool warnSwitchUnreachable         = true;
		bool errorSwitchUnreachable        = false;
		bool warnEmptyBody                 = false;
		bool warnMisleadingIndentation     = false;
		bool warnImplicitFallthrough       = false;
		bool gccWarningContext             = false;
		bool warnUnusedVariable            = false;
		bool errorUnusedVariable           = false;
		bool warnUnusedFunction            = false;
		bool errorUnusedFunction           = false;
		bool warnUnusedLabel               = false;
		bool errorUnusedLabel              = false;
		bool warnUnusedLocalTypedefs       = false;
		bool errorUnusedLocalTypedefs      = false;
		bool warnUnusedValue               = false;
		bool errorUnusedValue              = false;
		bool warnUninitialized             = false;
		bool errorUninitialized            = false;
		bool errorMaybeUninitialized       = false;
		bool warnCharSubscripts            = false;
		bool errorCharSubscripts           = false;
		bool warnSignCompare               = false;
		bool errorSignCompare              = false;
		bool warnIntInBoolContext          = false;
		bool errorIntInBoolContext         = false;
		bool warnBoolCompare               = false;
		bool errorBoolCompare              = false;
		bool warnEnumCompare               = false;
		bool errorEnumCompare              = false;
		bool warnTautologicalCompare       = false;
		bool errorTautologicalCompare      = false;
		bool warnTypeLimits                = false;
		bool errorTypeLimits               = false;
		bool warnFloatEqual                = false;
		bool errorFloatEqual               = false;
		bool warnUndef                     = false;
		bool errorUndef                    = false;
		bool warnMultichar                 = false;
		bool errorMultichar                = false;
		bool warnComment                   = false;
		bool errorComment                  = false;
		bool warnTrigraphs                 = true;
		bool errorTrigraphs                = false;
		bool warnSizeofPointerDiv          = false;
		bool errorSizeofPointerDiv         = false;
		bool warnSizeofArrayDiv            = false;
		bool errorSizeofArrayDiv           = false;
		bool warnMemsetTransposedArgs      = false;
		bool errorMemsetTransposedArgs     = false;
		bool warnMemsetEltSize             = false;
		bool errorMemsetEltSize            = false;
		bool warnSizeofPointerMemaccess    = false;
		bool errorSizeofPointerMemaccess   = false;
		bool warnSizeofArrayArgument       = true;
		bool errorSizeofArrayArgument      = false;
		bool warnArrayCompare              = false;
		bool errorArrayCompare             = false;
		bool warnXorUsedAsPow              = true;
		bool errorXorUsedAsPow             = false;
		bool warnBoolOperation             = false;
		bool errorBoolOperation            = false;
		bool warnPessimizingMove           = false;
		bool errorPessimizingMove          = false;
		bool warnRedundantMove             = false;
		bool errorRedundantMove            = false;
		bool warnShiftCountNegative        = true;
		bool errorShiftCountNegative       = false;
		bool warnShiftCountOverflow        = true;
		bool errorShiftCountOverflow       = false;
		bool warnShiftNegativeValue        = false;
		bool errorShiftNegativeValue       = false;
		bool warnInitSelf                  = false;
		bool warnAddress                   = false;
		bool errorAddress                  = false;
		bool warnUnusedParameter           = false;
		bool errorUnusedParameter          = false;
		int warnUnusedButSetVariableLevel  = 0;
		bool errorUnusedButSetVariable     = false;
		int warnUnusedButSetParameterLevel = 0;
		bool errorUnusedButSetParameter    = false;
		bool warnReturnType                = true;
		bool errorReturnType               = false;
		/// Promotes `-Wdangling-else` to an error when `-Werror` applies.
		bool errorDanglingElse          = false;
		bool errorParentheses           = false;
		bool errorLogicalNotParentheses = false;
		bool errorLogicalOp             = false;
		bool errorSwitchDefault         = false;
		bool errorEmptyBody             = false;
		bool errorMisleadingIndentation = false;
		bool errorImplicitFallthrough   = false;

		/// Enables grammar warnings selected by GCC-style warning arguments.
		void ApplyGccWarningOptions(std::span<const std::string> arguments) noexcept
		{
			gccWarningContext     = true;
			bool allWarnings      = false;
			bool suppressWarnings = false;
			std::optional<bool> parentheses;
			std::optional<bool> logicalNotParentheses;
			std::optional<bool> logicalOp;
			std::optional<bool> switchDefault;
			std::optional<bool> switchWarning;
			std::optional<bool> switchEnum;
			std::optional<bool> switchUnreachable;
			std::optional<bool> emptyBody;
			std::optional<bool> misleadingIndentation;
			std::optional<bool> implicitFallthrough;
			std::optional<bool> danglingElse;
			std::optional<bool> allWarningsAreErrors;
			std::optional<bool> parenthesesWarningsAreErrors;
			std::optional<bool> logicalNotParenthesesIsError;
			std::optional<bool> logicalOpIsError;
			std::optional<bool> switchDefaultIsError;
			std::optional<bool> switchIsError;
			std::optional<bool> switchEnumIsError;
			std::optional<bool> switchUnreachableIsError;
			std::optional<bool> emptyBodyIsError;
			std::optional<bool> misleadingIndentationIsError;
			std::optional<bool> implicitFallthroughIsError;
			std::optional<bool> returnType;
			std::optional<bool> returnTypeIsError;
			std::optional<bool> unusedGroup;
			std::optional<bool> unusedVariable;
			std::optional<bool> unusedVariableIsError;
			std::optional<bool> unusedFunction;
			std::optional<bool> unusedFunctionIsError;
			std::optional<bool> unusedLabel;
			std::optional<bool> unusedLabelIsError;
			std::optional<bool> unusedLocalTypedefs;
			std::optional<bool> unusedLocalTypedefsIsError;
			std::optional<bool> unusedValue;
			std::optional<bool> unusedValueIsError;
			std::optional<bool> uninitialized;
			std::optional<bool> uninitializedIsError;
			std::optional<bool> maybeUninitializedIsError;
			std::optional<bool> charSubscripts;
			std::optional<bool> charSubscriptsIsError;
			std::optional<bool> signCompare;
			std::optional<bool> signCompareIsError;
			std::optional<bool> intInBoolContext;
			std::optional<bool> intInBoolContextIsError;
			std::optional<bool> boolCompare;
			std::optional<bool> boolCompareIsError;
			std::optional<bool> enumCompare;
			std::optional<bool> enumCompareIsError;
			std::optional<bool> tautologicalCompare;
			std::optional<bool> tautologicalCompareIsError;
			std::optional<bool> typeLimits;
			std::optional<bool> typeLimitsIsError;
			std::optional<bool> floatEqual;
			std::optional<bool> floatEqualIsError;
			std::optional<bool> undef;
			std::optional<bool> undefIsError;
			std::optional<bool> multichar;
			std::optional<bool> multicharIsError;
			std::optional<bool> comment;
			std::optional<bool> commentIsError;
			std::optional<bool> trigraphs;
			std::optional<bool> trigraphsIsError;
			std::optional<bool> sizeofPointerDiv;
			std::optional<bool> sizeofPointerDivIsError;
			std::optional<bool> sizeofArrayDiv;
			std::optional<bool> sizeofArrayDivIsError;
			std::optional<bool> memsetTransposedArgs;
			std::optional<bool> memsetTransposedArgsIsError;
			std::optional<bool> memsetEltSize;
			std::optional<bool> memsetEltSizeIsError;
			std::optional<bool> sizeofPointerMemaccess;
			std::optional<bool> sizeofPointerMemaccessIsError;
			std::optional<bool> sizeofArrayArgument;
			std::optional<bool> sizeofArrayArgumentIsError;
			std::optional<bool> arrayCompare;
			std::optional<bool> arrayCompareIsError;
			std::optional<bool> xorUsedAsPow;
			std::optional<bool> xorUsedAsPowIsError;
			std::optional<bool> boolOperation;
			std::optional<bool> boolOperationIsError;
			std::optional<bool> pessimizingMove;
			std::optional<bool> pessimizingMoveIsError;
			std::optional<bool> redundantMove;
			std::optional<bool> redundantMoveIsError;
			std::optional<bool> shiftCountNegative;
			std::optional<bool> shiftCountNegativeIsError;
			std::optional<bool> shiftCountOverflow;
			std::optional<bool> shiftCountOverflowIsError;
			std::optional<bool> shiftNegativeValue;
			std::optional<bool> shiftNegativeValueIsError;
			std::optional<bool> initSelf;
			std::optional<bool> address;
			std::optional<bool> addressIsError;
			std::optional<bool> unusedParameter;
			std::optional<bool> unusedParameterIsError;
			std::optional<int> unusedButSetVariableLevel;
			std::optional<bool> unusedButSetVariableIsError;
			std::optional<int> unusedButSetParameterLevel;
			std::optional<bool> unusedButSetParameterIsError;
			bool extraWarnings = false;
			std::optional<bool> danglingElseIsError;
			const auto parseUnusedLevel = [](
				std::string_view argument, std::string_view option)->std::optional<int>
			{
				if (argument == option)
				{
					return 3;
				}

				if (argument.size() != option.size() + 2 ||
					!argument.starts_with(option) || argument[option.size()] != '=' ||
					argument.back() < '0' || argument.back() > '3')
				{
					return std::nullopt;
				}

				return argument.back() - '0';
			};

			for (const auto& argument : arguments)
			{
				if (const auto level = parseUnusedLevel(argument, "-Wunused-but-set-variable"))
				{
					unusedButSetVariableLevel = *level;
					continue;
				}

				if (const auto level = parseUnusedLevel(argument, "-Wunused-but-set-parameter"))
				{
					unusedButSetParameterLevel = *level;
					continue;
				}

				if (argument == "-w")
				{
					suppressWarnings = true;
				}
				else if (argument == "-Wall" || argument == "--all-warnings")
				{
					allWarnings = true;
				}
				else if (argument == "-Wextra" || argument == "--extra-warnings")
				{
					extraWarnings = true;
				}
				else if (argument == "-Wunused")
				{
					unusedGroup = true;
				}
				else if (argument == "-Wno-unused")
				{
					unusedGroup = false;
				}
				else if (argument == "-Wunused-variable")
				{
					unusedVariable = true;
				}
				else if (argument == "-Wno-unused-variable")
				{
					unusedVariable = false;
				}
				else if (argument == "-Wunused-function")
				{
					unusedFunction = true;
				}
				else if (argument == "-Wno-unused-function")
				{
					unusedFunction = false;
				}
				else if (argument == "-Wunused-label")
				{
					unusedLabel = true;
				}
				else if (argument == "-Wno-unused-label")
				{
					unusedLabel = false;
				}
				else if (argument == "-Wunused-local-typedefs")
				{
					unusedLocalTypedefs = true;
				}
				else if (argument == "-Wno-unused-local-typedefs")
				{
					unusedLocalTypedefs = false;
				}
				else if (argument == "-Wunused-value")
				{
					unusedValue = true;
				}
				else if (argument == "-Wno-unused-value")
				{
					unusedValue = false;
				}
				else if (argument == "-Wuninitialized")
				{
					uninitialized = true;
				}
				else if (argument == "-Wmaybe-uninitialized")
				{
					uninitialized = true;
				}
				else if (argument == "-Wno-uninitialized")
				{
					uninitialized = false;
				}
				else if (argument == "-Wno-maybe-uninitialized")
				{
					uninitialized = false;
				}
				else if (argument == "-Wchar-subscripts")
				{
					charSubscripts = true;
				}
				else if (argument == "-Wno-char-subscripts")
				{
					charSubscripts = false;
				}
				else if (argument == "-Wsign-compare")
				{
					signCompare = true;
				}
				else if (argument == "-Wno-sign-compare")
				{
					signCompare = false;
				}
				else if (argument == "-Wint-in-bool-context")
				{
					intInBoolContext = true;
				}
				else if (argument == "-Wno-int-in-bool-context")
				{
					intInBoolContext = false;
				}
				else if (argument == "-Wbool-compare")
				{
					boolCompare = true;
				}
				else if (argument == "-Wno-bool-compare")
				{
					boolCompare = false;
				}
				else if (argument == "-Wenum-compare")
				{
					enumCompare = true;
				}
				else if (argument == "-Wno-enum-compare")
				{
					enumCompare = false;
				}
				else if (argument == "-Wtautological-compare")
				{
					tautologicalCompare = true;
				}
				else if (argument == "-Wno-tautological-compare")
				{
					tautologicalCompare = false;
				}
				else if (argument == "-Wtype-limits")
				{
					typeLimits = true;
				}
				else if (argument == "-Wno-type-limits")
				{
					typeLimits = false;
				}
				else if (argument == "-Wfloat-equal")
				{
					floatEqual = true;
				}
				else if (argument == "-Wno-float-equal")
				{
					floatEqual = false;
				}
				else if (argument == "-Wundef")
				{
					undef = true;
				}
				else if (argument == "-Wno-undef")
				{
					undef = false;
				}
				else if (argument == "-Wmultichar")
				{
					multichar = true;
				}
				else if (argument == "-Wno-multichar")
				{
					multichar = false;
				}
				else if (argument == "-Wcomment")
				{
					comment = true;
				}
				else if (argument == "-Wno-comment")
				{
					comment = false;
				}
				else if (argument == "-Wtrigraphs")
				{
					trigraphs = true;
				}
				else if (argument == "-Wno-trigraphs")
				{
					trigraphs = false;
				}
				else if (argument == "-Wsizeof-pointer-div")
				{
					sizeofPointerDiv = true;
				}
				else if (argument == "-Wno-sizeof-pointer-div")
				{
					sizeofPointerDiv = false;
				}
				else if (argument == "-Wsizeof-array-div")
				{
					sizeofArrayDiv = true;
				}
				else if (argument == "-Wno-sizeof-array-div")
				{
					sizeofArrayDiv = false;
				}
				else if (argument == "-Wmemset-transposed-args")
				{
					memsetTransposedArgs = true;
				}
				else if (argument == "-Wno-memset-transposed-args")
				{
					memsetTransposedArgs = false;
				}
				else if (argument == "-Wmemset-elt-size")
				{
					memsetEltSize = true;
				}
				else if (argument == "-Wno-memset-elt-size")
				{
					memsetEltSize = false;
				}
				else if (argument == "-Wsizeof-pointer-memaccess")
				{
					sizeofPointerMemaccess = true;
				}
				else if (argument == "-Wno-sizeof-pointer-memaccess")
				{
					sizeofPointerMemaccess = false;
				}
				else if (argument == "-Wsizeof-array-argument")
				{
					sizeofArrayArgument = true;
				}
				else if (argument == "-Wno-sizeof-array-argument")
				{
					sizeofArrayArgument = false;
				}
				else if (argument == "-Warray-compare")
				{
					arrayCompare = true;
				}
				else if (argument == "-Wno-array-compare")
				{
					arrayCompare = false;
				}
				else if (argument == "-Wno-xor-used-as-pow")
				{
					xorUsedAsPow = false;
				}
				else if (argument == "-Wbool-operation")
				{
					boolOperation = true;
				}
				else if (argument == "-Wno-bool-operation")
				{
					boolOperation = false;
				}
				else if (argument == "-Wpessimizing-move")
				{
					pessimizingMove = true;
				}
				else if (argument == "-Wno-pessimizing-move")
				{
					pessimizingMove = false;
				}
				else if (argument == "-Wredundant-move")
				{
					redundantMove = true;
				}
				else if (argument == "-Wno-redundant-move")
				{
					redundantMove = false;
				}
				else if (argument == "-Wno-shift-count-negative")
				{
					shiftCountNegative = false;
				}
				else if (argument == "-Wno-shift-count-overflow")
				{
					shiftCountOverflow = false;
				}
				else if (argument == "-Wshift-negative-value")
				{
					shiftNegativeValue = true;
				}
				else if (argument == "-Wno-shift-negative-value")
				{
					shiftNegativeValue = false;
				}
				else if (argument == "-Winit-self")
				{
					initSelf = true;
				}
				else if (argument == "-Wno-init-self")
				{
					initSelf = false;
				}
				else if (argument == "-Waddress")
				{
					address = true;
				}
				else if (argument == "-Wno-address")
				{
					address = false;
				}
				else if (argument == "-Wunused-parameter")
				{
					unusedParameter = true;
				}
				else if (argument == "-Wno-unused-parameter")
				{
					unusedParameter = false;
				}
				else if (argument == "-Wno-unused-but-set-variable")
				{
					unusedButSetVariableLevel = 0;
				}
				else if (argument == "-Wno-unused-but-set-parameter")
				{
					unusedButSetParameterLevel = 0;
				}
				else if (argument == "-Wparentheses")
				{
					parentheses = true;
				}
				else if (argument == "-Wno-parentheses")
				{
					parentheses = false;
				}
				else if (argument == "-Wlogical-not-parentheses")
				{
					logicalNotParentheses = true;
				}
				else if (argument == "-Wno-logical-not-parentheses")
				{
					logicalNotParentheses = false;
				}
				else if (argument == "-Wlogical-op")
				{
					logicalOp = true;
				}
				else if (argument == "-Wno-logical-op")
				{
					logicalOp = false;
				}
				else if (argument == "-Wswitch-default")
				{
					switchDefault = true;
				}
				else if (argument == "-Wno-switch-default")
				{
					switchDefault = false;
				}
				else if (argument == "-Wswitch")
				{
					switchWarning = true;
				}
				else if (argument == "-Wno-switch")
				{
					switchWarning = false;
				}
				else if (argument == "-Wswitch-enum")
				{
					switchEnum = true;
				}
				else if (argument == "-Wno-switch-enum")
				{
					switchEnum = false;
				}
				else if (argument == "-Wswitch-unreachable")
				{
					switchUnreachable = true;
				}
				else if (argument == "-Wno-switch-unreachable")
				{
					switchUnreachable = false;
				}
				else if (argument == "-Wempty-body")
				{
					emptyBody = true;
				}
				else if (argument == "-Wno-empty-body")
				{
					emptyBody = false;
				}
				else if (argument == "-Wmisleading-indentation")
				{
					misleadingIndentation = true;
				}
				else if (argument == "-Wno-misleading-indentation")
				{
					misleadingIndentation = false;
				}
				else if (argument == "-Wimplicit-fallthrough" ||
					argument.starts_with("-Wimplicit-fallthrough="))
				{
					implicitFallthrough = argument != "-Wimplicit-fallthrough=0";
				}
				else if (argument == "-Wno-implicit-fallthrough")
				{
					implicitFallthrough = false;
				}
				else if (argument == "-Wdangling-else")
				{
					danglingElse = true;
				}
				else if (argument == "-Wno-dangling-else")
				{
					danglingElse = false;
				}
				else if (argument == "-Werror")
				{
					allWarningsAreErrors = true;
				}
				else if (argument == "-Wno-error")
				{
					allWarningsAreErrors = false;
				}
				else if (argument == "-Werror=dangling-else")
				{
					danglingElse        = true;
					danglingElseIsError = true;
				}
				else if (argument == "-Wno-error=dangling-else")
				{
					danglingElseIsError = false;
				}
				else if (argument == "-Werror=parentheses")
				{
					parentheses                  = true;
					parenthesesWarningsAreErrors = true;
				}
				else if (argument == "-Wno-error=parentheses")
				{
					parenthesesWarningsAreErrors = false;
				}
				else if (argument == "-Werror=logical-not-parentheses")
				{
					logicalNotParentheses        = true;
					logicalNotParenthesesIsError = true;
				}
				else if (argument == "-Wno-error=logical-not-parentheses")
				{
					logicalNotParenthesesIsError = false;
				}
				else if (argument == "-Werror=logical-op")
				{
					logicalOp        = true;
					logicalOpIsError = true;
				}
				else if (argument == "-Wno-error=logical-op")
				{
					logicalOpIsError = false;
				}
				else if (argument == "-Werror=switch-default")
				{
					switchDefault        = true;
					switchDefaultIsError = true;
				}
				else if (argument == "-Werror=switch")
				{
					switchWarning = true;
					switchIsError = true;
				}
				else if (argument == "-Wno-error=switch")
				{
					switchIsError = false;
				}
				else if (argument == "-Werror=switch-enum")
				{
					switchEnum        = true;
					switchEnumIsError = true;
				}
				else if (argument == "-Wno-error=switch-enum")
				{
					switchEnumIsError = false;
				}
				else if (argument == "-Werror=switch-unreachable")
				{
					switchUnreachable        = true;
					switchUnreachableIsError = true;
				}
				else if (argument == "-Wno-error=switch-unreachable")
				{
					switchUnreachableIsError = false;
				}
				else if (argument == "-Wno-error=switch-default")
				{
					switchDefaultIsError = false;
				}
				else if (argument == "-Werror=empty-body")
				{
					emptyBody        = true;
					emptyBodyIsError = true;
				}
				else if (argument == "-Wno-error=empty-body")
				{
					emptyBodyIsError = false;
				}
				else if (argument == "-Werror=misleading-indentation")
				{
					misleadingIndentation        = true;
					misleadingIndentationIsError = true;
				}
				else if (argument == "-Wno-error=misleading-indentation")
				{
					misleadingIndentationIsError = false;
				}
				else if (argument == "-Werror=implicit-fallthrough")
				{
					implicitFallthrough        = true;
					implicitFallthroughIsError = true;
				}
				else if (argument == "-Wno-error=implicit-fallthrough")
				{
					implicitFallthroughIsError = false;
				}
				else if (argument == "-Wreturn-type")
				{
					returnType = true;
				}
				else if (argument == "-Wno-return-type")
				{
					returnType = false;
				}
				else if (argument == "-Werror=return-type")
				{
					returnType        = true;
					returnTypeIsError = true;
				}
				else if (argument == "-Wno-error=return-type")
				{
					returnTypeIsError = false;
				}
				else if (argument == "-Werror=unused-variable")
				{
					unusedVariable        = true;
					unusedVariableIsError = true;
				}
				else if (argument == "-Wno-error=unused-variable")
				{
					unusedVariableIsError = false;
				}
				else if (argument == "-Werror=unused-function")
				{
					unusedFunction        = true;
					unusedFunctionIsError = true;
				}
				else if (argument == "-Wno-error=unused-function")
				{
					unusedFunctionIsError = false;
				}
				else if (argument == "-Werror=unused-label")
				{
					unusedLabel        = true;
					unusedLabelIsError = true;
				}
				else if (argument == "-Wno-error=unused-label")
				{
					unusedLabelIsError = false;
				}
				else if (argument == "-Werror=unused-local-typedefs")
				{
					unusedLocalTypedefs        = true;
					unusedLocalTypedefsIsError = true;
				}
				else if (argument == "-Wno-error=unused-local-typedefs")
				{
					unusedLocalTypedefsIsError = false;
				}
				else if (argument == "-Werror=unused-value")
				{
					unusedValue        = true;
					unusedValueIsError = true;
				}
				else if (argument == "-Wno-error=unused-value")
				{
					unusedValueIsError = false;
				}
				else if (argument == "-Werror=uninitialized")
				{
					uninitialized        = true;
					uninitializedIsError = true;
				}
				else if (argument == "-Werror=address")
				{
					address        = true;
					addressIsError = true;
				}
				else if (argument == "-Wno-error=address")
				{
					addressIsError = false;
				}
				else if (argument == "-Werror=maybe-uninitialized")
				{
					uninitialized             = true;
					maybeUninitializedIsError = true;
				}
				else if (argument == "-Werror=char-subscripts")
				{
					charSubscripts        = true;
					charSubscriptsIsError = true;
				}
				else if (argument == "-Werror=sign-compare")
				{
					signCompare        = true;
					signCompareIsError = true;
				}
				else if (argument == "-Werror=int-in-bool-context")
				{
					intInBoolContext        = true;
					intInBoolContextIsError = true;
				}
				else if (argument == "-Werror=bool-compare")
				{
					boolCompare        = true;
					boolCompareIsError = true;
				}
				else if (argument == "-Wno-error=bool-compare")
				{
					boolCompareIsError = false;
				}
				else if (argument == "-Werror=enum-compare")
				{
					enumCompare        = true;
					enumCompareIsError = true;
				}
				else if (argument == "-Wno-error=enum-compare")
				{
					enumCompareIsError = false;
				}
				else if (argument == "-Werror=tautological-compare")
				{
					tautologicalCompare        = true;
					tautologicalCompareIsError = true;
				}
				else if (argument == "-Wno-error=tautological-compare")
				{
					tautologicalCompareIsError = false;
				}
				else if (argument == "-Werror=type-limits")
				{
					typeLimits        = true;
					typeLimitsIsError = true;
				}
				else if (argument == "-Wno-error=type-limits")
				{
					typeLimitsIsError = false;
				}
				else if (argument == "-Werror=float-equal")
				{
					floatEqual        = true;
					floatEqualIsError = true;
				}
				else if (argument == "-Wno-error=float-equal")
				{
					floatEqualIsError = false;
				}
				else if (argument == "-Werror=undef")
				{
					undef        = true;
					undefIsError = true;
				}
				else if (argument == "-Wno-error=undef")
				{
					undefIsError = false;
				}
				else if (argument == "-Werror=multichar")
				{
					multichar        = true;
					multicharIsError = true;
				}
				else if (argument == "-Wno-error=multichar")
				{
					multicharIsError = false;
				}
				else if (argument == "-Werror=comment")
				{
					comment        = true;
					commentIsError = true;
				}
				else if (argument == "-Wno-error=comment")
				{
					commentIsError = false;
				}
				else if (argument == "-Werror=trigraphs")
				{
					trigraphs        = true;
					trigraphsIsError = true;
				}
				else if (argument == "-Wno-error=trigraphs")
				{
					trigraphsIsError = false;
				}
				else if (argument == "-Werror=sizeof-pointer-div")
				{
					sizeofPointerDiv        = true;
					sizeofPointerDivIsError = true;
				}
				else if (argument == "-Wno-error=sizeof-pointer-div")
				{
					sizeofPointerDivIsError = false;
				}
				else if (argument == "-Werror=sizeof-array-div")
				{
					sizeofArrayDiv        = true;
					sizeofArrayDivIsError = true;
				}
				else if (argument == "-Wno-error=sizeof-array-div")
				{
					sizeofArrayDivIsError = false;
				}
				else if (argument == "-Werror=memset-transposed-args")
				{
					memsetTransposedArgs        = true;
					memsetTransposedArgsIsError = true;
				}
				else if (argument == "-Wno-error=memset-transposed-args")
				{
					memsetTransposedArgsIsError = false;
				}
				else if (argument == "-Werror=memset-elt-size")
				{
					memsetEltSize        = true;
					memsetEltSizeIsError = true;
				}
				else if (argument == "-Wno-error=memset-elt-size")
				{
					memsetEltSizeIsError = false;
				}
				else if (argument == "-Werror=sizeof-pointer-memaccess")
				{
					sizeofPointerMemaccess        = true;
					sizeofPointerMemaccessIsError = true;
				}
				else if (argument == "-Wno-error=sizeof-pointer-memaccess")
				{
					sizeofPointerMemaccessIsError = false;
				}
				else if (argument == "-Werror=sizeof-array-argument")
				{
					sizeofArrayArgument        = true;
					sizeofArrayArgumentIsError = true;
				}
				else if (argument == "-Wno-error=sizeof-array-argument")
				{
					sizeofArrayArgumentIsError = false;
				}
				else if (argument == "-Werror=array-compare")
				{
					arrayCompare        = true;
					arrayCompareIsError = true;
				}
				else if (argument == "-Wno-error=array-compare")
				{
					arrayCompareIsError = false;
				}
				else if (argument == "-Werror=xor-used-as-pow")
				{
					xorUsedAsPow        = true;
					xorUsedAsPowIsError = true;
				}
				else if (argument == "-Wno-error=xor-used-as-pow")
				{
					xorUsedAsPowIsError = false;
				}
				else if (argument == "-Werror=bool-operation")
				{
					boolOperation        = true;
					boolOperationIsError = true;
				}
				else if (argument == "-Wno-error=bool-operation")
				{
					boolOperationIsError = false;
				}
				else if (argument == "-Werror=pessimizing-move")
				{
					pessimizingMove        = true;
					pessimizingMoveIsError = true;
				}
				else if (argument == "-Wno-error=pessimizing-move")
				{
					pessimizingMoveIsError = false;
				}
				else if (argument == "-Werror=redundant-move")
				{
					redundantMove        = true;
					redundantMoveIsError = true;
				}
				else if (argument == "-Wno-error=redundant-move")
				{
					redundantMoveIsError = false;
				}
				else if (argument == "-Werror=shift-count-negative")
				{
					shiftCountNegative        = true;
					shiftCountNegativeIsError = true;
				}
				else if (argument == "-Wno-error=shift-count-negative")
				{
					shiftCountNegativeIsError = false;
				}
				else if (argument == "-Werror=shift-count-overflow")
				{
					shiftCountOverflow        = true;
					shiftCountOverflowIsError = true;
				}
				else if (argument == "-Wno-error=shift-count-overflow")
				{
					shiftCountOverflowIsError = false;
				}
				else if (argument == "-Werror=shift-negative-value")
				{
					shiftNegativeValue        = true;
					shiftNegativeValueIsError = true;
				}
				else if (argument == "-Wno-error=shift-negative-value")
				{
					shiftNegativeValueIsError = false;
				}
				else if (argument == "-Wno-error=int-in-bool-context")
				{
					intInBoolContextIsError = false;
				}
				else if (argument == "-Wno-error=sign-compare")
				{
					signCompareIsError = false;
				}
				else if (argument == "-Wno-error=char-subscripts")
				{
					charSubscriptsIsError = false;
				}
				else if (argument == "-Wno-error=maybe-uninitialized")
				{
					maybeUninitializedIsError = false;
				}
				else if (argument == "-Wno-error=uninitialized")
				{
					uninitializedIsError = false;
				}
				else if (argument == "-Werror=unused-parameter")
				{
					unusedParameter        = true;
					unusedParameterIsError = true;
				}
				else if (argument == "-Wno-error=unused-parameter")
				{
					unusedParameterIsError = false;
				}
				else if (argument == "-Werror=unused-but-set-variable")
				{
					unusedButSetVariableLevel   = 3;
					unusedButSetVariableIsError = true;
				}
				else if (argument == "-Wno-error=unused-but-set-variable")
				{
					unusedButSetVariableIsError = false;
				}
				else if (argument == "-Werror=unused-but-set-parameter")
				{
					unusedButSetParameterLevel   = 3;
					unusedButSetParameterIsError = true;
				}
				else if (argument == "-Wno-error=unused-but-set-parameter")
				{
					unusedButSetParameterIsError = false;
				}
			}

			warnDanglingElse = !suppressWarnings &&
				danglingElse.value_or(parentheses.value_or(allWarnings));
			warnParentheses = !suppressWarnings && parentheses.value_or(allWarnings);
			warnLogicalNotParentheses = !suppressWarnings &&
				logicalNotParentheses.value_or(allWarnings);
			warnLogicalOp         = !suppressWarnings && logicalOp.value_or(false);
			warnSwitchDefault     = !suppressWarnings && switchDefault.value_or(false);
			warnSwitch            = !suppressWarnings && switchWarning.value_or(allWarnings);
			warnSwitchEnum        = !suppressWarnings && switchEnum.value_or(false);
			warnSwitchUnreachable = !suppressWarnings && switchUnreachable.value_or(true);
			warnEmptyBody         = !suppressWarnings && emptyBody.value_or(extraWarnings);
			warnMisleadingIndentation = !suppressWarnings &&
				misleadingIndentation.value_or(allWarnings);
			warnImplicitFallthrough = !suppressWarnings &&
				implicitFallthrough.value_or(extraWarnings);
			warnUnusedVariable = !suppressWarnings &&
				unusedVariable.value_or(unusedGroup.value_or(allWarnings));
			warnUnusedFunction = !suppressWarnings &&
				unusedFunction.value_or(unusedGroup.value_or(allWarnings));
			warnUnusedLabel = !suppressWarnings &&
				unusedLabel.value_or(unusedGroup.value_or(allWarnings));
			warnUnusedLocalTypedefs = !suppressWarnings &&
				unusedLocalTypedefs.value_or(unusedGroup.value_or(allWarnings));
			warnUnusedValue = !suppressWarnings &&
				unusedValue.value_or(unusedGroup.value_or(allWarnings));
			warnUninitialized = !suppressWarnings &&
				uninitialized.value_or(allWarnings || extraWarnings);
			warnCharSubscripts   = !suppressWarnings && charSubscripts.value_or(allWarnings);
			warnSignCompare      = !suppressWarnings && signCompare.value_or(allWarnings || extraWarnings);
			warnIntInBoolContext = !suppressWarnings && intInBoolContext.value_or(allWarnings);
			warnBoolCompare      = !suppressWarnings && boolCompare.value_or(allWarnings);
			warnEnumCompare      = !suppressWarnings && enumCompare.value_or(true);
			warnTautologicalCompare = !suppressWarnings &&
				tautologicalCompare.value_or(allWarnings);
			warnTypeLimits = !suppressWarnings && typeLimits.value_or(extraWarnings);
			warnFloatEqual = !suppressWarnings && floatEqual.value_or(false);
			warnUndef      = !suppressWarnings && undef.value_or(false);
			warnMultichar  = !suppressWarnings && multichar.value_or(false);
			warnComment    = !suppressWarnings && comment.value_or(allWarnings || extraWarnings);
			warnTrigraphs  = !suppressWarnings && trigraphs.value_or(true);
			warnSizeofPointerDiv = !suppressWarnings &&
				sizeofPointerDiv.value_or(allWarnings);
			warnSizeofArrayDiv = !suppressWarnings && sizeofArrayDiv.value_or(allWarnings);
			warnMemsetTransposedArgs = !suppressWarnings &&
				memsetTransposedArgs.value_or(allWarnings);
			warnMemsetEltSize = !suppressWarnings && memsetEltSize.value_or(allWarnings);
			warnSizeofPointerMemaccess = !suppressWarnings &&
				sizeofPointerMemaccess.value_or(allWarnings);
			warnSizeofArrayArgument = !suppressWarnings && sizeofArrayArgument.value_or(true);
			warnArrayCompare        = !suppressWarnings && arrayCompare.value_or(allWarnings);
			warnXorUsedAsPow        = !suppressWarnings && xorUsedAsPow.value_or(true);
			warnBoolOperation       = !suppressWarnings && boolOperation.value_or(allWarnings);
			warnPessimizingMove     = !suppressWarnings && pessimizingMove.value_or(allWarnings);
			warnRedundantMove       = !suppressWarnings && redundantMove.value_or(extraWarnings);
			warnShiftCountNegative  = !suppressWarnings && shiftCountNegative.value_or(true);
			warnShiftCountOverflow  = !suppressWarnings && shiftCountOverflow.value_or(true);
			warnShiftNegativeValue  = !suppressWarnings && shiftNegativeValue.value_or(false);
			warnInitSelf = !suppressWarnings &&
				initSelf.value_or(allWarnings) && warnUninitialized;
			warnAddress = !suppressWarnings && address.value_or(allWarnings);
			warnUnusedParameter = !suppressWarnings && unusedParameter.value_or(
				extraWarnings && unusedGroup.value_or(allWarnings));
			warnUnusedButSetVariableLevel = suppressWarnings ? 0 :
			unusedButSetVariableLevel.value_or(unusedGroup.value_or(allWarnings) ? 3 : 0);
			warnUnusedButSetParameterLevel = suppressWarnings ? 0 :
			unusedButSetParameterLevel.value_or(
				extraWarnings && unusedGroup.value_or(allWarnings) ? 3 : 0);
			errorDanglingElse = danglingElseIsError.value_or(
				parenthesesWarningsAreErrors.value_or(allWarningsAreErrors.value_or(false)));
			errorParentheses = parenthesesWarningsAreErrors.value_or(allWarningsAreErrors.value_or(false));
			errorLogicalNotParentheses = logicalNotParenthesesIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorLogicalOp = logicalOpIsError.value_or(allWarningsAreErrors.value_or(false));
			errorSwitchDefault = switchDefaultIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorSwitch     = switchIsError.value_or(allWarningsAreErrors.value_or(false));
			errorSwitchEnum = switchEnumIsError.value_or(allWarningsAreErrors.value_or(false));
			errorSwitchUnreachable = switchUnreachableIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorEmptyBody = emptyBodyIsError.value_or(allWarningsAreErrors.value_or(false));
			errorMisleadingIndentation = misleadingIndentationIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorImplicitFallthrough = implicitFallthroughIsError.value_or(
				allWarningsAreErrors.value_or(false));
			warnReturnType  = !suppressWarnings && returnType.value_or(true);
			errorReturnType = returnTypeIsError.value_or(allWarningsAreErrors.value_or(false));
			errorUnusedVariable = unusedVariableIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorUnusedFunction = unusedFunctionIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorUnusedLabel = unusedLabelIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorUnusedLocalTypedefs = unusedLocalTypedefsIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorUnusedValue = unusedValueIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorUninitialized = uninitializedIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorAddress = addressIsError.value_or(allWarningsAreErrors.value_or(false));
			errorMaybeUninitialized = maybeUninitializedIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorCharSubscripts = charSubscriptsIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorSignCompare = signCompareIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorIntInBoolContext = intInBoolContextIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorBoolCompare = boolCompareIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorEnumCompare = enumCompareIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorTautologicalCompare = tautologicalCompareIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorTypeLimits = typeLimitsIsError.value_or(allWarningsAreErrors.value_or(false));
			errorFloatEqual = floatEqualIsError.value_or(allWarningsAreErrors.value_or(false));
			errorUndef      = undefIsError.value_or(allWarningsAreErrors.value_or(false));
			errorMultichar  = multicharIsError.value_or(allWarningsAreErrors.value_or(false));
			errorComment    = commentIsError.value_or(allWarningsAreErrors.value_or(false));
			errorTrigraphs  = trigraphsIsError.value_or(allWarningsAreErrors.value_or(false));
			errorSizeofPointerDiv = sizeofPointerDivIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorSizeofArrayDiv = sizeofArrayDivIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorMemsetTransposedArgs = memsetTransposedArgsIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorMemsetEltSize = memsetEltSizeIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorSizeofPointerMemaccess = sizeofPointerMemaccessIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorSizeofArrayArgument = sizeofArrayArgumentIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorArrayCompare = arrayCompareIsError.value_or(allWarningsAreErrors.value_or(false));
			errorXorUsedAsPow = xorUsedAsPowIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorBoolOperation = boolOperationIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorPessimizingMove = pessimizingMoveIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorRedundantMove = redundantMoveIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorShiftCountNegative = shiftCountNegativeIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorShiftCountOverflow = shiftCountOverflowIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorShiftNegativeValue = shiftNegativeValueIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorUnusedParameter = unusedParameterIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorUnusedButSetVariable = unusedButSetVariableIsError.value_or(
				allWarningsAreErrors.value_or(false));
			errorUnusedButSetParameter = unusedButSetParameterIsError.value_or(
				allWarningsAreErrors.value_or(false));
		}

		const Preprocessor::MacroMap& Macros() const noexcept
		{
			return shared_macros ? *shared_macros : predefined_macros;
		}
	};

	// A top-level item of the translation unit as the grammar parsed it: a
	// contiguous slice of tokens, nodes and diagnostics that depends on nothing
	// outside its own tokens, which is what lets a later parse reuse it.
	struct TopLevelItem
	{
		std::uint32_t first_token;
		std::uint32_t token_end;
		std::uint32_t sig_count;
		std::uint32_t node_begin;
		std::uint32_t node_end;
		std::uint32_t diag_begin;
		std::uint32_t diag_end;
		// Names the parser knew when the item began: a parse that knows others may
		// read the same tokens differently, so the item is only reused under this hash.
		std::uint64_t names_hash;
		bool reusable;
		// Index of the matched item in `reuse->previous->TopLevelItems()` when
		// reused via TryReuseItem, or UINT32_MAX when newly parsed.
		std::uint32_t prev_item_index = ~std::uint32_t {0};
	};

	class ParseTree;

	struct ParseMetrics
	{
		std::uint64_t lexNs           = 0;
		std::uint64_t preprocessingNs = 0;
		std::uint64_t grammarNs       = 0;
		std::uint64_t auxiliaryNs     = 0;
		std::size_t reusedNodes       = 0;
		bool reusedPreprocessing      = false;
	};

	// Describes how a new parse relates to an earlier one: `previous` was parsed
	// from the text in which `old_length` bytes at `offset` were replaced by
	// `new_length` bytes to give the text being parsed. Items of `previous` that
	// lie outside that edit are copied instead of re-parsed.
	struct ParseReuse
	{
		const ParseTree* previous = nullptr;
		std::size_t offset        = 0;
		std::size_t old_length    = 0;
		std::size_t new_length    = 0;
		/** True only when directives, physical lines and macro options are unchanged. */
		bool directivesUnchanged = false;
	};

	namespace detail
	{
		void ParseWithGrammar(
			ParseTree& tree,
			const PreprocessorResult& preprocessing,
			std::stop_token stop,
			const Preprocessor::MacroMap* macros,
			const ParseReuse* reuse,
			const TypeNameOracle* type_names);
	} // namespace detail

	// Initial recursive-descent grammar layer over the lossless lexer. It parses
	// translation-unit items and compound statements while retaining token ranges
	// for declaration/expression forms not yet covered by dedicated productions.
	class ParseTree
	{
	public:
		static constexpr std::size_t RootNode = 0;

		static ParseTree Parse(std::string_view source, CppStandard standard = CppStandard::Cpp20);

		static ParseTree Parse(std::string_view source, const ParserOptions& options);

		// Cooperative cancellation: the grammar pass polls `stop` between
		// top-level items. A cancelled tree is partial; check Cancelled() and
		// discard it.
		// `lexed`, when given, must be Lexer(source).Lex(); it skips the lexing
		// pass (the LSP keeps tokens current via Lexer::Relex).
		static ParseTree Parse(
			std::string_view source,
			const ParserOptions& options,
			std::stop_token stop,
			const std::vector<Token>* lexed = nullptr,
			const ParseReuse* reuse = nullptr);

		// Immutable document buffers are retained, not copied. `lexed` must
		// describe this exact source version; a null buffer lexes it once.
		static ParseTree ParseSnapshot(
			std::shared_ptr<const std::string> source,
			const ParserOptions& options,
			std::stop_token stop = {},
			std::shared_ptr<const std::vector<Token>> lexed = {},
			const ParseReuse* reuse = nullptr);

		std::string_view Source() const noexcept
		{
			return m_source;
		}

		CppStandard Standard() const noexcept
		{
			return m_standard;
		}

		const std::vector<Token>& Tokens() const noexcept
		{
			return m_shared_tokens ? *m_shared_tokens : m_tokens;
		}

		// SoA nodes - primary access
		const GrammarNodeSoA& NodesSoA() const noexcept
		{
			return m_nodes_soa;
		}

		const std::vector<GrammarDiagnostic>& Diagnostics() const noexcept
		{
			return m_diagnostics;
		}

		const std::vector<PreprocessorDirective>& Directives() const noexcept
		{
			return mPreprocessing.directives;
		}

		/// Source ranges outside inactive conditional groups.
		const std::vector<ActiveSourceRange>& ActiveRanges() const noexcept
		{
			return mPreprocessing.active_ranges;
		}

		/// Active `#define` / `#undef` of the file in source order, function-like included.
		const std::vector<MacroEvent>& MacroEvents() const noexcept
		{
			return mPreprocessing.macro_events;
		}

		/// The macro resolver the file was parsed with; null when none was given.
		const std::shared_ptr<const MacroResolver>& MacroResolverRef() const noexcept
		{
			return m_macro_resolver;
		}

		/// Object-like replacement of a name supplied by the parser's predefined macros.
		[[nodiscard]] std::string_view PredefinedReplacement(std::string_view name) const
		{
			if (!mPredefinedMacros)
			{
				return {};
			}

			const auto found = mPredefinedMacros->find(std::string(name));
			return found == mPredefinedMacros->end() ? std::string_view {}: found->second;
		}

		/// Returns the live object-like replacement from the resolver or local directive timeline.
		/// The returned text is owned; undefined and function-like macros return an empty string.
		[[nodiscard]] std::string ObjectReplacement(
			std::string_view name,
			std::size_t offset) const;

		// Header type oracle the file was parsed with (may be null): later layers
		// consult it for names declared in headers, which the local model never binds.
		std::shared_ptr<const TypeNameOracle> TypeNames() const noexcept
		{
			return m_type_names;
		}

		const std::vector<TopLevelItem>& Items() const noexcept
		{
			return m_items;
		}

		// Top-level items copied from the previous tree instead of parsed.
		std::size_t ReusedItems() const noexcept
		{
			return m_reused_items;
		}

		/** Stage timings and reuse counts for this immutable parse result. */
		[[nodiscard]] const ParseMetrics& Metrics() const noexcept
		{
			return mMetrics;
		}

		bool Cancelled() const noexcept
		{
			return m_cancelled;
		}

		// Identifier tokens the grammar treated as invisible because a predefined
		// macro expands to mere decoration (`class EXPORT Name`, `_GLIBCXX_NOEXCEPT`).
		// Name extraction that reads raw tokens must skip them too.
		bool IsDecorationToken(std::size_t token) const noexcept
		{
			return token < m_decoration.size() && m_decoration[token] != 0;
		}

		std::string_view Text(const Token& token) const noexcept
		{
			return m_source.substr(token.offset, token.length);
		}

		std::vector<std::size_t> Children(std::size_t node_index) const;

		// Classifies a GrammarKind::Requirement node (see RequirementKind).
		// Anything else answers Simple.
		[[nodiscard]] RequirementKind RequirementKindOf(std::size_t node) const noexcept;

		// Allocation-free direct-child traversal. The tree must outlive the range.
		class ChildRange
		{
		public:
			class Iterator
			{
			public:
				using value_type        = std::size_t;
				using difference_type   = std::ptrdiff_t;
				using iterator_category = std::forward_iterator_tag;

				Iterator() = default;

				std::size_t operator * () const noexcept
				{
					return m_index;
				}

				Iterator & operator++() noexcept;

				Iterator operator++(int) noexcept
				{
					auto old = *this;
					++(*this);
					return old;
				}

				bool operator==(const Iterator& other) const noexcept = default;

			private:
				friend class ChildRange;

				Iterator(
					const GrammarNodeSoA* soa,
					std::size_t index,
					std::size_t end,
					std::size_t parent) :
					m_soa(soa), m_index(index), m_end(end), m_parent(parent)
				{
					Seek();
				}

				void Seek() noexcept;

				const GrammarNodeSoA* m_soa = nullptr;
				std::size_t m_index         = 0;
				std::size_t m_end           = 0;
				std::size_t m_parent        = 0;
			};

			Iterator begin() const noexcept
			{
				return {m_soa, m_begin, m_end, m_parent};
			}

			Iterator end() const noexcept
			{
				return {m_soa, m_end, m_end, m_parent};
			}

		private:
			friend class ParseTree;

			ChildRange(
				const GrammarNodeSoA* soa,
				std::size_t begin,
				std::size_t end,
				std::size_t parent) :
				m_soa(soa), m_begin(begin), m_end(end), m_parent(parent) {}

			const GrammarNodeSoA* m_soa;
			std::size_t m_begin;
			std::size_t m_end;
			std::size_t m_parent;
		};

		ChildRange DirectChildren(std::size_t node_index) const noexcept;

		bool IsDescendant(std::size_t node_index, std::size_t candidate) const noexcept;

		void HoldSource(std::shared_ptr<const std::string> owned);

		std::shared_ptr<const std::string> SharedSource() const noexcept
		{
			return m_owned_source;
		}

		/** Backing container estimate, excluding source. */
		[[nodiscard]] std::size_t StorageBytes() const noexcept;

		// Drops the tree's claim on the source text and the view of it. Afterwards
		// only the tokens, nodes, items and diagnostics may be used (that is all a
		// parse reusing this tree reads); call it only on a tree nobody else holds.
		void ReleaseSource() noexcept
		{
			m_owned_source.reset();
			m_source = {};
		}

		// Pre-computed token classification masks for RuleEngine/linter fast paths
		// Built once per ParseTree, used for dense iteration without branching
		const std::vector<std::uint8_t>& TokenKindMask() const noexcept
		{
			return m_token_kind_mask;
		}

		const std::vector<std::uint32_t>& IdentifierTokens() const noexcept
		{
			return m_identifier_tokens;
		}

		const std::vector<std::uint32_t>& DirectiveTokens() const noexcept
		{
			return m_directive_tokens;
		}

	private:
		friend class GrammarParser;

		friend void detail::ParseWithGrammar(
			ParseTree&,
			const PreprocessorResult&,
			std::stop_token,
			const Preprocessor::MacroMap*,
			const ParseReuse*,
			const TypeNameOracle*);

		// Called by GrammarParser after parsing to build auxiliary structures
		void BuildAuxiliary();

		void Build(const ParserOptions& options, std::stop_token stop, const ParseReuse* reuse);

		std::shared_ptr<const std::string> m_owned_source;
		std::shared_ptr<const TypeNameOracle> m_type_names;
		std::string_view m_source;
		CppStandard m_standard             = CppStandard::Cpp20;
		bool mWarnDanglingElse             = false;
		bool mErrorDanglingElse            = false;
		bool mWarnParentheses              = false;
		bool mErrorParentheses             = false;
		bool mWarnLogicalNotParentheses    = false;
		bool mErrorLogicalNotParentheses   = false;
		bool mWarnLogicalOp                = false;
		bool mErrorLogicalOp               = false;
		bool mWarnSwitchDefault            = false;
		bool mErrorSwitchDefault           = false;
		bool mWarnSwitch                   = false;
		bool mWarnSwitchEnum               = false;
		bool mErrorSwitch                  = false;
		bool mErrorSwitchEnum              = false;
		bool mWarnSwitchUnreachable        = true;
		bool mErrorSwitchUnreachable       = false;
		bool mWarnEmptyBody                = false;
		bool mErrorEmptyBody               = false;
		bool mWarnMisleadingIndentation    = false;
		bool mErrorMisleadingIndentation   = false;
		bool mWarnImplicitFallthrough      = false;
		bool mErrorImplicitFallthrough     = false;
		bool mWarnUndef                    = false;
		bool mErrorUndef                   = false;
		bool mWarnUninitialized            = false;
		bool mErrorUninitialized           = false;
		bool mWarnInitSelf                 = false;
		bool mWarnAddress                  = false;
		bool mErrorAddress                 = false;
		bool mWarnUnusedVariable           = false;
		bool mErrorUnusedVariable          = false;
		bool mWarnCharSubscripts           = false;
		bool mErrorCharSubscripts          = false;
		bool mWarnSignCompare              = false;
		bool mErrorSignCompare             = false;
		bool mWarnIntInBoolContext         = false;
		bool mErrorIntInBoolContext        = false;
		bool mWarnUnusedValue              = false;
		bool mErrorUnusedValue             = false;
		int mWarnUnusedButSetVariableLevel = 0;
		bool mErrorUnusedButSetVariable    = false;
		bool mWarnUnusedFunction           = false;
		bool mErrorUnusedFunction          = false;
		bool mWarnUnusedLocalTypedefs      = false;
		bool mErrorUnusedLocalTypedefs     = false;
		bool mWarnUnusedParameter          = false;
		bool mErrorUnusedParameter         = false;
		bool mWarnUnusedLabel              = false;
		bool mErrorUnusedLabel             = false;
		bool mWarnMultichar                = false;
		bool mErrorMultichar               = false;
		bool mWarnComment                  = false;
		bool mErrorComment                 = false;
		bool mWarnTrigraphs                = true;
		bool mErrorTrigraphs               = false;
		bool mWarnSizeofPointerDiv         = false;
		bool mErrorSizeofPointerDiv        = false;
		bool mWarnSizeofArrayDiv           = false;
		bool mErrorSizeofArrayDiv          = false;
		bool mWarnMemsetTransposedArgs     = false;
		bool mErrorMemsetTransposedArgs    = false;
		bool mWarnMemsetEltSize            = false;
		bool mErrorMemsetEltSize           = false;
		bool mWarnSizeofPointerMemaccess   = false;
		bool mErrorSizeofPointerMemaccess  = false;
		bool mWarnSizeofArrayArgument      = true;
		bool mErrorSizeofArrayArgument     = false;
		bool mWarnArrayCompare             = false;
		bool mErrorArrayCompare            = false;
		bool mWarnXorUsedAsPow             = true;
		bool mErrorXorUsedAsPow            = false;
		bool mWarnBoolOperation            = false;
		bool mErrorBoolOperation           = false;
		bool mWarnPessimizingMove          = false;
		bool mErrorPessimizingMove         = false;
		bool mWarnRedundantMove            = false;
		bool mErrorRedundantMove           = false;
		bool mWarnShiftCountNegative       = true;
		bool mErrorShiftCountNegative      = false;
		bool mWarnShiftCountOverflow       = true;
		bool mErrorShiftCountOverflow      = false;
		bool mWarnShiftNegativeValue       = false;
		bool mErrorShiftNegativeValue      = false;
		std::vector<Token> m_tokens;
		std::shared_ptr<const std::vector<Token>> m_shared_tokens;
		GrammarNodeSoA m_nodes_soa; // SoA layout (primary)
		std::vector<GrammarDiagnostic> m_diagnostics;
		PreprocessorResult mPreprocessing;
		std::shared_ptr<const MacroResolver> m_macro_resolver;
		std::shared_ptr<const Preprocessor::MacroMap> mPredefinedMacros;
		bool m_cancelled = false;
		std::vector<std::uint8_t> m_decoration;
		std::vector<TopLevelItem> m_items;
		std::size_t m_reused_items = 0;
		ParseMetrics mMetrics;

		// Pre-computed auxiliary data for fast queries
		std::vector<std::uint8_t>
		m_token_kind_mask;                              // 1 = trivia (whitespace/comment), 0 = significant
		std::vector<std::uint32_t> m_identifier_tokens; // indices of all identifier tokens
		std::vector<std::uint32_t> m_directive_tokens;  // indices of all directive tokens
	};

} // namespace heimdall
