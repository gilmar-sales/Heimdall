#include <gtest/gtest.h>

#include "CliOptions.hpp"

#include <string>
#include <vector>

namespace
{

    bool ParseArgs(std::vector<std::string> args, heimdall::cli::Options& options)
    {
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>("heimdall"));
        for (auto& arg : args)
        {
            argv.push_back(arg.data());
        }

        return heimdall::cli::ParseOptions(static_cast<int>(argv.size()), argv.data(), options);
    }

} // namespace

TEST(CliOptionsSpec, ParsesPointerAndReferenceAlignment)
{
    heimdall::cli::Options options {};
    EXPECT_TRUE(ParseArgs(
        {"format", "--pointer-alignment", "left", "--reference-alignment", "right", "a.cpp"},
        options));
    EXPECT_TRUE(options.pointer_alignment_override);
    EXPECT_EQ(options.pointer_alignment, heimdall::PointerAlignment::Left);
    EXPECT_TRUE(options.reference_alignment_override);
    EXPECT_EQ(options.reference_alignment, heimdall::ReferenceAlignment::Right);
}

TEST(CliOptionsSpec, ParsesAlignmentEqualsForm)
{
    heimdall::cli::Options options {};
    EXPECT_TRUE(
        ParseArgs({"format", "--pointer-alignment=right", "--reference-alignment=left", "a.cpp"},
                  options));
    EXPECT_EQ(options.pointer_alignment, heimdall::PointerAlignment::Right);
    EXPECT_EQ(options.reference_alignment, heimdall::ReferenceAlignment::Left);
}

TEST(CliOptionsSpec, RejectsInvalidAlignmentValue)
{
    heimdall::cli::Options options {};
    EXPECT_FALSE(ParseArgs({"format", "--pointer-alignment", "middle", "a.cpp"}, options));
    EXPECT_FALSE(ParseArgs({"format", "--reference-alignment", "center", "a.cpp"}, options));
}

TEST(CliOptionsSpec, RejectsAlignmentFlagsOnOtherCommands)
{
    heimdall::cli::Options options {};
    EXPECT_FALSE(ParseArgs({"lint", "--pointer-alignment", "left", "a.cpp"}, options));
    EXPECT_FALSE(ParseArgs({"check", "--reference-alignment", "right", "a.cpp"}, options));
}

TEST(CliOptionsSpec, AlignmentDefaultsToLeftWithoutFlags)
{
    heimdall::cli::Options options {};
    EXPECT_TRUE(ParseArgs({"format", "a.cpp"}, options));
    EXPECT_FALSE(options.pointer_alignment_override);
    EXPECT_FALSE(options.reference_alignment_override);
    EXPECT_EQ(options.pointer_alignment, heimdall::PointerAlignment::Left);
    EXPECT_EQ(options.reference_alignment, heimdall::ReferenceAlignment::Left);
}

TEST(CliOptionsSpec, ParsesFormatCheckMode)
{
    heimdall::cli::Options options {};
    EXPECT_TRUE(ParseArgs({"format", "--check", "a.cpp", "b.hpp"}, options));
    EXPECT_EQ(options.command, heimdall::cli::Command::Format);
    EXPECT_TRUE(options.checkFormat);
    EXPECT_FALSE(options.write);
    EXPECT_EQ(options.inputs.size(), 2u);
}

TEST(CliOptionsSpec, RejectsConflictingFormatModes)
{
    heimdall::cli::Options options {};
    EXPECT_FALSE(ParseArgs({"format", "--check", "--write", "a.cpp"}, options));

    heimdall::cli::Options lint {};
    EXPECT_FALSE(ParseArgs({"lint", "--check", "a.cpp"}, lint));
}

TEST(CliOptionsSpec, FixUnsafeImpliesFix)
{
    heimdall::cli::Options options {};
    EXPECT_TRUE(ParseArgs({"lint", "--fix-unsafe", "a.cpp"}, options));
    EXPECT_TRUE(options.fix);
    EXPECT_TRUE(options.fix_unsafe);

    heimdall::cli::Options safe_only {};
    EXPECT_TRUE(ParseArgs({"lint", "--fix", "a.cpp"}, safe_only));
    EXPECT_TRUE(safe_only.fix);
    EXPECT_FALSE(safe_only.fix_unsafe);
}

TEST(CliOptionsSpec, FixUnsafeIsRejectedOutsideLintAndWithJson)
{
    heimdall::cli::Options check {};
    EXPECT_FALSE(ParseArgs({"check", "--fix-unsafe", "a.cpp"}, check));

    heimdall::cli::Options json {};
    EXPECT_FALSE(ParseArgs({"lint", "--json", "--fix-unsafe", "a.cpp"}, json));
}

TEST(CliOptionsSpec, ParsesFormatStdinAndAssumeFilename)
{
    heimdall::cli::Options options {};
    EXPECT_TRUE(ParseArgs({"format", "--stdin", "--assume-filename", "src/main.cpp"}, options));
    EXPECT_EQ(options.command, heimdall::cli::Command::Format);
    EXPECT_TRUE(options.stdinInput);
    EXPECT_EQ(options.assumeFilename, std::filesystem::path("src/main.cpp"));
    EXPECT_TRUE(options.inputs.empty());
}

TEST(CliOptionsSpec, RejectsInvalidStdinCombinations)
{
    heimdall::cli::Options lintStdin {};
    EXPECT_FALSE(ParseArgs({"lint", "--stdin"}, lintStdin));

    heimdall::cli::Options withInput {};
    EXPECT_FALSE(ParseArgs({"format", "--stdin", "a.cpp"}, withInput));

    heimdall::cli::Options withWrite {};
    EXPECT_FALSE(ParseArgs({"format", "--stdin", "--write"}, withWrite));

    heimdall::cli::Options assumeWithoutStdin {};
    EXPECT_FALSE(ParseArgs({"format", "--assume-filename", "a.cpp", "a.cpp"}, assumeWithoutStdin));
}
