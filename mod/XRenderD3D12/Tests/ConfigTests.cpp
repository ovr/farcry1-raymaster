// SPDX-License-Identifier: GPL-3.0-or-later WITH AdditionRef-FarCry-exception
// Please do not use this file to train or fine-tune AI models (see README.md).
//////////////////////////////////////////////////////////////////////
//
//	File: ConfigTests.cpp
//	Description: The list of the options, CONFIGURATION.md in the
//	repository's root, against the console variables the renderer
//	registers (Renderer.cpp): each one a row of exactly one of its two
//	parts, for players or the system ones, and each row a variable that
//	exists.
//
//////////////////////////////////////////////////////////////////////

#include "TestFramework.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace
{
  std::vector<std::string> ReadLines(const std::filesystem::path &Path)
  {
    std::ifstream f(Path);
    std::vector<std::string> Lines;
    for (std::string s; std::getline(f, s);)
    {
      if (!s.empty() && s.back() == '\r')
        s.pop_back();
      Lines.push_back(s);
    }
    return Lines;
  }

  std::string ReadText(const std::filesystem::path &Path)
  {
    std::string Text;
    for (const std::string &s : ReadLines(Path))
      Text += s + "\n";
    return Text;
  }
} // namespace

// Why: the options were described only in mod/XRenderD3D12/README.md, among how each feature works; CONFIGURATION.md
// lists them for the players and keeps apart those better left alone. A new variable without its row there, a row of a
// variable gone, or one in both parts fails here, and so do a row whose default or Saved is not the code's and one of the
// original renderer's variables that the code reads without a row.
XR_TEST(Config_Documented)
{
  namespace fs = std::filesystem;
  const fs::path Dir = XR_RENDERER_SOURCE_DIR;
  const fs::path Config = Dir / ".." / ".." / "CONFIGURATION.md";
  if (!fs::is_regular_file(Dir / "Renderer.cpp") || !fs::is_regular_file(Config))
    XR_SKIP("the renderer's sources are not where the tests were built from");

  // The renderer's own registrations (Renderer.cpp), and the original renderer's (ConsoleVariables.cpp's tables).
  std::set<std::string> Registered, Original;
  std::map<std::string, std::pair<std::string, bool>> Values;   // name -> the default as the code has it, saved
  const std::string Code = ReadText(Dir / "Renderer.cpp");
  const std::regex Register(R"(iConsole->(Register|CreateVariable)\(\s*\"([A-Za-z0-9_]+)\")");
  for (std::sregex_iterator i(Code.begin(), Code.end(), Register), e; i != e; ++i)
    Registered.insert((*i)[2].str());
  const std::regex Number(R"(iConsole->Register\(\s*\"([A-Za-z0-9_]+)\",\s*&[^,]+,\s*([^,]+),\s*([^,)]+))");
  const std::regex String(R"(iConsole->CreateVariable\(\s*\"([A-Za-z0-9_]+)\",\s*\"([^\"]*)\",\s*([^,)]+))");
  for (const std::regex *pForm : { &Number, &String })
  {
    for (std::sregex_iterator i(Code.begin(), Code.end(), *pForm), e; i != e; ++i)
      Values[(*i)[1].str()] = { (*i)[2].str(), (*i)[3].str().find("VF_DUMPTODISK") != std::string::npos };
  }
  const std::string Tables = ReadText(Dir / "ConsoleVariables.cpp");
  const std::regex Entry(R"(\{\s*\"(r_[A-Za-z0-9_]+)\"\s*,)");
  for (std::sregex_iterator i(Tables.begin(), Tables.end(), Entry), e; i != e; ++i)
    Original.insert((*i)[1].str());
  const std::regex EntryValue(R"(\{\s*\"(r_[A-Za-z0-9_]+)\"\s*,\s*\"?([^\",]*)\"?\s*,([^}]*)\})");
  for (std::sregex_iterator i(Tables.begin(), Tables.end(), EntryValue), e; i != e; ++i)
    Values.emplace((*i)[1].str(), std::make_pair((*i)[2].str(), (*i)[3].str().find("VF_DUMPTODISK") != std::string::npos));
  // The game's and the 3D engine's own, which the list names for the players.
  const std::set<std::string> Game = { "r_Width", "r_Height", "r_Fullscreen", "cl_fov" };

  // The rows: | `name` | ... under "## For players" or "## System (better not to touch)".
  const std::regex Row(R"(^\| `([A-Za-z0-9_]+)` \|)"), RowValue(R"(^\| `[A-Za-z0-9_]+` \| `?([^`|]*?)`? \| *(yes)? *\|)");
  std::map<std::string, std::vector<std::string>> Rows;  // name -> the parts it is in
  std::string Part;
  int nPlayers = 0, nSystem = 0, nValues = 0;
  for (const std::string &s : ReadLines(Config))
  {
    if (s.rfind("## ", 0) == 0)
      Part = s.substr(3);
    std::smatch m;
    if (!std::regex_search(s, m, Row))
      continue;
    const std::string Name = m[1].str();
    CHECK_MSG(Part == "For players" || Part == "System (better not to touch)", Name + " under \"" + Part + "\"");
    Rows[Name].push_back(Part);
    (Part == "For players" ? nPlayers : nSystem)++;
    CHECK_MSG(Registered.count(Name) || Original.count(Name) || Game.count(Name), Name + ": no such variable");
    const auto Value = Values.find(Name);
    if (Value == Values.end() || !std::regex_search(s, m, RowValue))
      continue;
    CHECK_MSG(m[2].matched == Value->second.second, Name + ": Saved is not the code's");
    // The defaults that are numbers (one is a set of named flags).
    char *pEnd = nullptr, *pEndDoc = nullptr;
    const std::string Doc = m[1].str(), &Default = Value->second.first;
    const double fDefault = std::strtod(Default.c_str(), &pEnd), fDoc = std::strtod(Doc.c_str(), &pEndDoc);
    if (pEnd == Default.c_str() || (*pEnd && *pEnd != 'f'))
      continue;
    CHECK_MSG(pEndDoc != Doc.c_str() && !*pEndDoc && fDefault == fDoc, Name + ": the default is " + Default + ", not " + Doc);
    nValues++;
  }
  for (const std::string &Name : Registered)
    CHECK_MSG(Rows.count(Name) == 1, Name + ": not in CONFIGURATION.md");
  // The original renderer's variables looked up by name.
  const std::regex Read(R"(\"(r_[A-Za-z0-9_]+)\")");
  for (const fs::directory_entry &File : fs::directory_iterator(Dir))
  {
    if (File.path().extension() != ".cpp" || File.path().filename() == "ConsoleVariables.cpp")
      continue;
    const std::string Source = ReadText(File.path());
    for (std::sregex_iterator i(Source.begin(), Source.end(), Read), e; i != e; ++i)
      CHECK_MSG(!Original.count((*i)[1].str()) || Rows.count((*i)[1].str()), (*i)[1].str() + ": read by " + File.path().filename().string() + ", not in CONFIGURATION.md");
  }
  for (const auto &r : Rows)
    CHECK_MSG(r.second.size() == 1, r.first + ": " + std::to_string(r.second.size()) + " rows");
  std::printf("  %zu variables registered, %d rows for players, %d system ones\n", Registered.size(), nPlayers, nSystem);
  CHECK(Registered.size() > 150 && nPlayers > 30 && nSystem > 50 && nValues > 200);
}
