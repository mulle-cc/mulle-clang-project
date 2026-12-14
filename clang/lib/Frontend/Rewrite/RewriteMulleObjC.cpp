//===-- RewriteMulleObjC.cpp - ObjC-to-C rewriter for mulle-objc ----------===//
//
// Rewrites Objective-C source to equivalent C code targeting the mulle-objc
// runtime. Activated via -rewrite-mulle-objc.
//
//===----------------------------------------------------------------------===//

#include "clang/AST/AST.h"
#include "clang/AST/ASTConsumer.h"
#include "clang/AST/Attr.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/MacroArgs.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Pragma.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "clang/Lex/Token.h"
#include "clang/Lex/TokenLexer.h"
#include <algorithm>
#include "clang/Basic/TokenKinds.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Rewrite/Core/Rewriter.h"
#include "clang/Rewrite/Frontend/ASTConsumers.h"
#include "clang/Rewrite/Frontend/FrontendActions.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/Path.h"
#include <memory>
#include <set>
#include <vector>

using namespace clang;
using llvm::RewriteBuffer;

// Defined in ExprConstant.cpp — shared with CGObjCMulleRuntime
extern "C" uint32_t MulleObjCUniqueIdHashForString(std::string s);
extern "C" int      MulleObjCChar5StringIs64Bit(char *src, size_t len);
extern "C" uint64_t MulleObjCChar5StringEncode64(char *src, size_t len);
extern "C" int      MulleObjCChar7StringIs64Bit(char *src, size_t len);
extern "C" uint64_t MulleObjCChar7StringEncode64(char *src, size_t len);

namespace {

// @mulle-objc@ inline header rewriting >
// Records #import directives for inline rewriting.
// Each entry represents one #import and may have child imports (nested #imports).
struct ImportEntry {
  SourceLocation HashLoc;                  // location of '#'
  FileID         FID;                      // FileID of the imported file
  std::string    FilePath;                 // resolved path
  bool           IsAngled;                 // <foo.h> vs "foo.h"
  std::vector<ImportEntry> Children;       // nested #imports within this file
};

// @mulle-objc@ inline header rewriting: find real #pragma pack directives >
// Headers routinely mention "#pragma pack" in comments.  A raw text search
// treats that prose as a directive and rejects the whole header, so lex the
// buffer and only match actual directives.  Returns the offset of the '#'
// that starts the directive, or StringRef::npos.
static size_t MulleFindPragmaPackDirective(FileID FID, StringRef Text,
                                           SourceManager &SM,
                                           const LangOptions &LangOpts) {
  llvm::MemoryBufferRef Buffer(Text, "<mulle-objc-header>");
  Lexer Lex(FID, Buffer, SM, LangOpts);

  std::vector<Token> Tokens;
  Token Tok;
  for (;;) {
    Lex.LexFromRawLexer(Tok);
    if (Tok.is(tok::eof))
      break;
    Tokens.push_back(Tok);
  }

  for (size_t I = 0; I + 2 < Tokens.size(); ++I) {
    if (!Tokens[I].is(tok::hash) || !Tokens[I].isAtStartOfLine())
      continue;
    if (!Tokens[I + 1].is(tok::raw_identifier) ||
        Tokens[I + 1].getRawIdentifier() != "pragma")
      continue;
    if (Tokens[I + 2].is(tok::raw_identifier) &&
        Tokens[I + 2].getRawIdentifier() == "pack")
      return SM.getFileOffset(Tokens[I].getLocation());
  }
  return StringRef::npos;
}
// @mulle-objc@ inline header rewriting: find real #pragma pack directives <

class MulleImportTracker : public PPCallbacks {
  SourceManager              &SM;
  DiagnosticsEngine          &Diags;
  FileID                      MainFID;
  std::vector<ImportEntry>   &Imports;     // top-level imports from main file
  // All imported FileIDs (for #import-inside-#include detection)
  std::set<FileID>           &ImportedFIDs;
  // Stack of (parent FileID → children vector) for building the tree
  // Top of stack is the current file's import list
  std::vector<std::pair<FileID, std::vector<ImportEntry>*>> Stack_;
  // Pending: #import seen but FileChanged not yet fired
  struct Pending {
    SourceLocation HashLoc;
    std::string    FilePath;
    bool           IsAngled;
    FileID         ParentFID;
  };
  std::vector<Pending> Pending_;
public:
  MulleImportTracker(SourceManager &SM, DiagnosticsEngine &Diags,
                     FileID MainFID, std::vector<ImportEntry> &Imports,
                     std::set<FileID> &ImportedFIDs)
      : SM(SM), Diags(Diags), MainFID(MainFID), Imports(Imports),
        ImportedFIDs(ImportedFIDs) {
    Stack_.push_back({ MainFID, &Imports });
  }

  void InclusionDirective(SourceLocation HashLoc,
                          const Token &IncludeTok,
                          StringRef FileName,
                          bool IsAngled,
                          CharSourceRange FilenameRange,
                          OptionalFileEntryRef File,
                          StringRef SearchPath,
                          StringRef RelativePath,
                          const Module *SuggestedModule,
                          bool ModuleImported,
                          SrcMgr::CharacteristicKind FileType) override
  {
    if (!File) return;
    bool isImport = (IncludeTok.getIdentifierInfo()->getPPKeywordID() == tok::pp_import);
    if (!isImport) return;

    FileID fromFID = SM.getFileID(HashLoc);

    // #import inside a #include'd (non-system) header — error
    if (!SM.isInSystemHeader(HashLoc) &&
        fromFID != MainFID &&
        ImportedFIDs.find(fromFID) == ImportedFIDs.end()) {
      Diags.Report(HashLoc, Diags.getCustomDiagID(
          DiagnosticsEngine::Error,
          "--mulle-objc-emit-c: #import inside a #include'd header is not "
          "supported; use #ifdef __OBJC__ to guard ObjC declarations"));
      return;
    }

    // Only track imports from main file or from other #import'd files.
    // Both quoted and angled imports are tracked; angled imports are not
    // C includes and their headers may contain further #import directives.
    if (fromFID == MainFID || ImportedFIDs.count(fromFID))
      Pending_.push_back({ HashLoc, std::string(File->getName()), IsAngled, fromFID });
  }

  void FileChanged(SourceLocation Loc, FileChangeReason Reason,
                   SrcMgr::CharacteristicKind FileType,
                   FileID PrevFID) override
  {
    if (Reason == ExitFile) {
      // Pop stack when leaving a file
      if (!Stack_.empty() && Stack_.back().first == PrevFID)
        Stack_.pop_back();
      return;
    }
    if (Reason != EnterFile || Pending_.empty())
      return;
    FileID FID = SM.getFileID(Loc);
    if (FID.isInvalid()) return;

    // Match by file path, not by position — #includes also fire FileChanged
    // and would cause back() to match the wrong pending entry.
    auto FERef = SM.getFileEntryRefForID(FID);
    if (!FERef) return;
    StringRef EnteredPath = FERef->getName();
    auto it = std::find_if(Pending_.begin(), Pending_.end(),
                           [&](const Pending &P) { return P.FilePath == EnteredPath; });
    if (it == Pending_.end()) return;
    auto P = *it;
    Pending_.erase(it);
    // Find the parent's children list
    std::vector<ImportEntry> *parentList = &Imports;
    for (auto &s : Stack_)
      if (s.first == P.ParentFID) { parentList = s.second; break; }

    parentList->push_back({ P.HashLoc, FID, P.FilePath, P.IsAngled, {} });
    ImportedFIDs.insert(FID);
    // Push this file onto the stack so its nested #imports attach to it
    Stack_.push_back({ FID, &parentList->back().Children });
  }
};
// @mulle-objc@ inline header rewriting <

// @mulle-objc@ dependency directive in macro bodies >
// @dependency inside a macro body is only a token sequence, not an AST decl.
// Blank it while the macro is being defined so the emitted macro expands to
// nothing instead of carrying ObjC syntax into the C output.
class MulleDependencyMacroRewriter : public PPCallbacks {
  SourceManager &SM;
  Rewriter      &Rewrite;
public:
  MulleDependencyMacroRewriter(SourceManager &SM, Rewriter &Rewrite)
      : SM(SM), Rewrite(Rewrite) {}

  void MacroDefined(const Token &MacroNameTok,
                    const MacroDirective *MD) override {
    const MacroInfo *MI = MD ? MD->getMacroInfo() : nullptr;
    if (!MI)
      return;

    for (const Token &T : MI->tokens()) {
      if (!T.isObjCAtKeyword(tok::objc_dependency))
        continue;

      SourceLocation At = T.getLocation();
      if (At.isInvalid())
        continue;

      const char *Start = SM.getCharacterData(At);
      // The token location can point at the identifier after the leading '@'.
      // Include the '@' so the whole directive disappears from the macro body.
      const char *FileStart = SM.getCharacterData(
          SM.getLocForStartOfFile(SM.getFileID(At)));
      if (Start > FileStart && Start[ -1] == '@')
        --Start;
      SourceLocation ReplaceAt =
          At.getLocWithOffset(Start - SM.getCharacterData(At));
      const char *P     = Start;
      while (*P && *P != '\n' && *P != '\r' && *P != ';')
        ++P;

      const char *End = P;
      if (*P == ';')
        ++End;
      else {
        // Preserve a macro line continuation backslash.
        while (End > Start &&
               (End[ -1] == ' ' || End[ -1] == '\t' || End[ -1] == '\r'))
          --End;
        if (End > Start && End[ -1] == '\\')
          --End;
      }
      if (End > Start)
        Rewrite.ReplaceText(ReplaceAt, End - Start, " ");
    }
  }
};
// @mulle-objc@ dependency directive in macro bodies <

// @mulle-objc@ emit-c selective macro expansion >
//
// Macros that must be expanded before rewriting opt in explicitly:
//
//   #pragma mulle_objc_macro_push
//   #define NS_DURING ...
//   #pragma mulle_objc_macro_pop
//
// Every macro defined while the push/pop depth is nonzero is expanded at its
// top-level uses in the main file.  Macros defined outside those regions stay
// untouched, so configuration macros and assert-style wrappers are preserved
// without AST-based guessing.
struct MulleMacroExpansionInfo {
  unsigned Start = 0;
  unsigned Length = 0;
  std::string Text;
};

struct MulleMacroExpansionState {
  FileID MainFID;
  std::set<const MacroInfo *> ForcedMacros;
  std::vector<MulleMacroExpansionInfo> Expansions;
  unsigned PragmaDepth = 0;
};

static bool MulleTokenIsObjCAtKeyword(const Token &T) {
  return T.getObjCKeywordID() != tok::objc_not_keyword;
}

static std::string MulleTokenSpelling(Preprocessor &PP, const Token &T) {
  std::string Spelling = PP.getSpelling(T);
  if (MulleTokenIsObjCAtKeyword(T) &&
      (Spelling.empty() || Spelling[0] != '@'))
    Spelling.insert(Spelling.begin(), '@');
  return Spelling;
}

class MulleMacroPragmaHandler : public PragmaHandler {
  MulleMacroExpansionState &State;
  bool IsPush;

public:
  MulleMacroPragmaHandler(StringRef Name, MulleMacroExpansionState &State,
                          bool IsPush)
      : PragmaHandler(Name), State(State), IsPush(IsPush) {}

  void HandlePragma(Preprocessor &, PragmaIntroducer, Token &) override {
    if (IsPush)
      ++State.PragmaDepth;
    else if (State.PragmaDepth)
      --State.PragmaDepth;
  }
};

static std::string
MulleBuildMacroExpansionText(Preprocessor &PP, const MacroInfo *MI,
                             SourceLocation End, const Token &MacroNameTok,
                             const MacroArgs *Args) {
  std::vector<Token> ArgToks;
  if (Args) {
    for (unsigned I = 0, E = Args->getNumMacroArguments(); I != E; ++I) {
      const Token *Arg = Args->getUnexpArgument(I);
      unsigned Len = MacroArgs::getArgLength(Arg);
      ArgToks.insert(ArgToks.end(), Arg, Arg + Len + 1);
    }
  }

  auto Deleter = [&PP](MacroArgs *A) {
    if (A)
      A->destroy(PP);
  };
  std::unique_ptr<MacroArgs, decltype(Deleter)> Cloned(nullptr, Deleter);
  if (MI->isFunctionLike())
    Cloned.reset(MacroArgs::create(
        MI, ArgToks, Args ? Args->isVarargsElidedUse() : false, PP));

  Token NameTok = MacroNameTok;
  TokenLexer TL(NameTok, End, const_cast<MacroInfo *>(MI),
                MI->isFunctionLike() ? Cloned.release() : nullptr, PP);

  std::string Text;
  bool PendingAt = false;
  for (;;) {
    if (!TL.peekNextPPToken())
      break;
    Token T;
    if (!TL.Lex(T))
      break;
    if (T.is(tok::eof))
      break;
    if (T.is(tok::at)) {
      PendingAt = true;
      continue;
    }
    bool IsObjCKeyword = MulleTokenIsObjCAtKeyword(T);
    if (!Text.empty() && T.hasLeadingSpace() && !PendingAt)
      Text.push_back(' ');
    if (PendingAt && !IsObjCKeyword)
      Text.push_back('@');
    Text += MulleTokenSpelling(PP, T);
    PendingAt = false;
  }
  return Text;
}

class MulleMacroExpansionRecorder : public PPCallbacks {
  SourceManager &SM;
  Preprocessor &PP;
  MulleMacroExpansionState &State;

public:
  MulleMacroExpansionRecorder(SourceManager &SM, Preprocessor &PP,
                              MulleMacroExpansionState &State)
      : SM(SM), PP(PP), State(State) {}

  void MacroDefined(const Token &, const MacroDirective *MD) override {
    if (!State.PragmaDepth || !MD)
      return;
    const MacroInfo *MI = MD->getMacroInfo();
    if (MI && !MI->isBuiltinMacro())
      State.ForcedMacros.insert(MI);
  }

  void MacroExpands(const Token &MacroNameTok, const MacroDefinition &MD,
                    SourceRange Range, const MacroArgs *Args) override {
    const MacroInfo *MI = MD.getMacroInfo();
    if (!MI || MI->isBuiltinMacro() || !State.ForcedMacros.count(MI))
      return;

    SourceLocation Begin = Range.getBegin();
    SourceLocation End = Range.getEnd();
    if (!Begin.isValid() || !End.isValid())
      return;
    if (SM.getFileID(Begin) != State.MainFID ||
        SM.getFileID(End) != State.MainFID)
      return;
    if (SM.isMacroBodyExpansion(Begin) || SM.isMacroArgExpansion(Begin))
      return;

    unsigned Start = SM.getFileOffset(Begin);
    SourceLocation EndAfter =
        Lexer::getLocForEndOfToken(End, 0, SM, PP.getLangOpts());
    if (!EndAfter.isValid())
      EndAfter = End;
    unsigned Limit = SM.getFileOffset(EndAfter);
    if (Limit <= Start)
      return;

    std::string Text =
        MulleBuildMacroExpansionText(PP, MI, End, MacroNameTok, Args);
    if (Text.empty())
      return;

    State.Expansions.push_back({Start, Limit - Start, std::move(Text)});
  }
};

class MulleMacroPreprocessAction : public PreprocessOnlyAction {
  MulleMacroExpansionState &State;

public:
  explicit MulleMacroPreprocessAction(MulleMacroExpansionState &State)
      : State(State) {}

protected:
  void ExecuteAction() override {
    CompilerInstance &CI = getCompilerInstance();
    Preprocessor &PP = CI.getPreprocessor();
    State.MainFID = CI.getSourceManager().getMainFileID();

    // PreprocessOnlyAction calls PP.IgnorePragmas(), but named handlers still
    // take precedence, so the opt-in pragmas remain active.
    PP.AddPragmaHandler(new MulleMacroPragmaHandler(
        "mulle_objc_macro_push", State, true));
    PP.AddPragmaHandler(new MulleMacroPragmaHandler(
        "mulle_objc_macro_pop", State, false));
    PP.addPPCallbacks(std::make_unique<MulleMacroExpansionRecorder>(
        CI.getSourceManager(), PP, State));

    PreprocessOnlyAction::ExecuteAction();
  }
};

static bool MulleApplyMacroExpansions(std::string &Text,
                                      const MulleMacroExpansionState &State) {
  if (State.Expansions.empty())
    return false;

  std::vector<const MulleMacroExpansionInfo *> Sorted;
  Sorted.reserve(State.Expansions.size());
  for (const auto &Info : State.Expansions)
    Sorted.push_back(&Info);

  std::sort(Sorted.begin(), Sorted.end(),
            [](const MulleMacroExpansionInfo *L,
               const MulleMacroExpansionInfo *R) {
              return L->Start > R->Start;
            });

  bool Changed = false;
  unsigned LastStart = ~0U;
  for (const MulleMacroExpansionInfo *Info : Sorted) {
    if (Info->Start == LastStart)
      continue;
    if (Info->Start + Info->Length > Text.size())
      continue;
    // Applied ranges are visited from right to left.  Reject an overlapping
    // range instead of corrupting the text with a stale offset.
    if (Info->Start + Info->Length > LastStart)
      continue;
    Text.replace(Info->Start, Info->Length, Info->Text);
    LastStart = Info->Start;
    Changed = true;
  }
  return Changed;
}

static bool MulleIsMacroPragmaLine(StringRef Line) {
  Line = Line.ltrim(" \t\r");
  if (!Line.consume_front("#"))
    return false;
  Line = Line.ltrim(" \t");
  if (!Line.consume_front("pragma"))
    return false;
  Line = Line.ltrim(" \t");
  Line = Line.substr(0, Line.find_first_of(" \t\r"));
  return Line == "mulle_objc_macro_push" ||
         Line == "mulle_objc_macro_pop";
}

static void MulleStripMacroPragmas(std::string &Text) {
  std::string Out;
  Out.reserve(Text.size());

  size_t Pos = 0;
  while (Pos < Text.size()) {
    size_t LineEnd = Text.find('\n', Pos);
    size_t Limit = (LineEnd == std::string::npos) ? Text.size() : LineEnd;
    StringRef Line(Text.data() + Pos, Limit - Pos);
    if (!MulleIsMacroPragmaLine(Line)) {
      Out.append(Text, Pos, Line.size());
      if (LineEnd != std::string::npos)
        Out.push_back('\n');
    }
    if (LineEnd == std::string::npos)
      break;
    Pos = LineEnd + 1;
  }
  Text = std::move(Out);
}

static bool MulleMacroReadMainFile(CompilerInstance &CI,
                                   StringRef MainFileName,
                                   std::string &Text) {
  for (const auto &Remapped : CI.getPreprocessorOpts().RemappedFileBuffers) {
    if (StringRef(Remapped.first) == MainFileName) {
      Text = Remapped.second->getBuffer().str();
      return true;
    }
  }

  auto BufferOrErr = CI.getFileManager().getBufferForFile(MainFileName);
  if (!BufferOrErr)
    return false;
  Text = (*BufferOrErr)->getBuffer().str();
  return true;
}

static bool MulleMacroExpandMainFile(CompilerInstance &CI,
                                     StringRef MainFileName,
                                     std::string &Text, bool &Changed,
                                     const CompilerInvocation &Invocation) {
  static constexpr unsigned MaxExpansionPasses = 32;
  Changed = false;
  for (unsigned Iteration = 0; Iteration != MaxExpansionPasses; ++Iteration) {
    MulleMacroExpansionState State;
    auto Buffer =
        llvm::MemoryBuffer::getMemBufferCopy(Text, MainFileName);

    auto PreprocessInvocation =
        std::make_shared<CompilerInvocation>(Invocation);
    PreprocessInvocation->getPreprocessorOpts().RetainRemappedFileBuffers =
        true;
    PreprocessInvocation->getPreprocessorOpts().addRemappedFile(
        MainFileName, Buffer.get());

    CompilerInstance PreprocessCI(PreprocessInvocation);
    PreprocessCI.setVirtualFileSystem(CI.getVirtualFileSystemPtr());
    PreprocessCI.createDiagnostics(new IgnoringDiagConsumer());

    MulleMacroPreprocessAction Action(State);
    if (!PreprocessCI.ExecuteAction(Action))
      return false;

    if (!MulleApplyMacroExpansions(Text, State))
      break;
    Changed = true;
  }
  return true;
}

// @mulle-objc@ emit-c selective macro expansion <

// @mulle-objc@ copy cstring property >
//
// Emit the '.bits' initializer of a property for the C output. Keep this in
// sync with CGObjCMulleRuntime::GeneratePropertyList, otherwise the emitted C
// loadinfo describes different property semantics than the native path.
//
static std::string
MulleObjCPropertyBitsInitializer( const ObjCPropertyDecl *PD, uint32_t setterId)
{
  std::string   S;
  uint32_t      bits;
  auto          attrs      = PD->getPropertyAttributes();
  auto          nullability = PD->getType()->getNullability();

  bits  = (attrs & ObjCPropertyAttribute::kind_readonly)        ? 0x00001 : 0x0;
  bits |= (attrs & ObjCPropertyAttribute::kind_retain)          ? 0x00008 : 0x0;
  if( ! (attrs & ObjCPropertyAttribute::kind_copy_cstring))
    bits |= (attrs & ObjCPropertyAttribute::kind_copy)          ? 0x00010 : 0x0;
  bits |= (attrs & ObjCPropertyAttribute::kind_copy_cstring)    ? 0x200000 : 0x0;
  bits |= (nullability == NullabilityKind::NonNull)             ? 0x00080 : 0x0;
  bits |= (attrs & ObjCPropertyAttribute::kind_class)           ? 0x00200 : 0x0;
  bits |= (attrs & ObjCPropertyAttribute::kind_dynamic)         ? 0x00400 : 0x0;
  bits |= (attrs & ObjCPropertyAttribute::kind_forward)          ? 0x100000 : 0x0;
  bits |= (attrs & ObjCPropertyAttribute::kind_nonserializable) ? 0x00800 : 0x0;
  bits |= (attrs & ObjCPropertyAttribute::kind_container)       ? 0x01000 : 0x0;
  bits |= (attrs & ObjCPropertyAttribute::kind_relationship)    ? 0x02000 : 0x0;
  bits |= (attrs & ObjCPropertyAttribute::kind_observable)      ? 0x04000 : 0x0;
  bits |= (attrs & ObjCPropertyAttribute::kind_noautorelease)   ? 0x08000 : 0x0;

  if( PD->getType()->hasPointerRepresentation())
  {
    if( setterId && nullability != NullabilityKind::NonNull)
      bits |= 0x10000;  // release via setter possible
    if( PD->getType()->hasObjCPointerRepresentation() && PD->isRetaining())
      bits |= 0x20000;  // release via -autorelease possible
  }

  if( ! bits)
    return S;

  llvm::raw_string_ostream L(S);
  L << ",\n           .bits       = 0x";
  L.write_hex(bits);
  L << "U";
  return S;
}
// @mulle-objc@ copy cstring property <


// @mulle-objc@ MetaABI voidptr-packed param >
//
// A single parameter that fits into a void * is passed by value in the
// MetaABI slot, not by address. Convert the slot contents to the declared
// parameter type.
//
static std::string
MulleObjCMetaABIPackedValueExpr(QualType T, const std::string &TypeName,
                                const std::string &ParamName)
{
  if (T->isIntegralOrEnumerationType())
    return "(" + TypeName + ")(intptr_t) " + ParamName;
  if (T->isAnyPointerType() || T->isObjCObjectPointerType())
    return "(" + TypeName + ") " + ParamName;
  return "*(" + TypeName + " *) &" + ParamName;
}
// @mulle-objc@ MetaABI voidptr-packed param <


// @mulle-objc@ nil/NULL message argument >
//
// A nil/NULL message argument expands from a macro, so its rewritten text
// comes out empty. Emit a '0' initializer instead, because an empty one is
// invalid C ('&(T){ }' is rejected by e.g. tcc).
//
static SourceLocation
MulleObjCExpansionBegin(SourceManager &SM, SourceLocation Loc)
{
  if (! Loc.isValid())
    return Loc;
  // Macro arguments already point at their source-level tokens. Macro bodies
  // spell at the definition, which is only usable when the entire range is
  // that macro. Mixed expressions need the invocation range.
  if (SM.isMacroArgExpansion(Loc))
    return SM.getSpellingLoc(Loc);
  if (SM.isMacroBodyExpansion(Loc)) {
    CharSourceRange R = SM.getExpansionRange(Loc);
    if (R.isValid())
      return R.getBegin();
  }
  return Loc;
}

static SourceLocation
MulleObjCExpansionEnd(SourceManager &SM, SourceLocation Loc)
{
  if (! Loc.isValid())
    return Loc;
  if (SM.isMacroArgExpansion(Loc))
    return SM.getSpellingLoc(Loc);
  if (SM.isMacroBodyExpansion(Loc)) {
    CharSourceRange R = SM.getExpansionRange(Loc);
    if (R.isValid())
      return R.getEnd();
  }
  return Loc;
}

static SourceRange
MulleObjCSpellingRange(Rewriter &Rewrite, SourceRange R)
{
  SourceManager &SM = Rewrite.getSourceMgr();
  SourceLocation Begin = R.getBegin();
  SourceLocation End   = R.getEnd();

  // Keep the established rendering for an expression that is itself one
  // macro expansion (bare nil, NULL, etc.).
  if (Begin.isMacroID() && End.isMacroID() &&
      SM.getExpansionLoc(Begin) == SM.getExpansionLoc(End)) {
    SourceLocation SpellBegin = SM.getSpellingLoc(Begin);
    SourceLocation SpellEnd   = SM.getSpellingLoc(End);
    if (SpellBegin.isValid() && SpellEnd.isValid())
      return SourceRange(SpellBegin, SpellEnd);
  }

  // Map either end independently. An expression such as 'p == nil' has a
  // macro expansion only at its trailing edge; a macro spelling location
  // points into the definition and yields empty or oversized text.
  return SourceRange(MulleObjCExpansionBegin(SM, Begin),
                     MulleObjCExpansionEnd(SM, End));
}

std::string
MulleObjCRewrittenMessageArgument( Rewriter &Rewrite, const Expr *Arg, ASTContext &Context)
{
  std::string   S;
  const Expr   *E = Arg->IgnoreParenImpCasts();

  // Rebuild conditionals from their subexpressions. Taking the rewritten text
  // of the whole range fails when the trailing arm is a macro expansion such
  // as 'nil': its spelling location points into the macro definition.
  if (auto *CO = dyn_cast<ConditionalOperator>(E)) {
    std::string Cond  = MulleObjCRewrittenMessageArgument(Rewrite, CO->getCond(), Context);
    std::string True  = MulleObjCRewrittenMessageArgument(Rewrite, CO->getTrueExpr(), Context);
    std::string False = MulleObjCRewrittenMessageArgument(Rewrite, CO->getFalseExpr(), Context);
    if (! Cond.empty() && ! True.empty() && ! False.empty())
      return "(" + Cond + ") ? (" + True + ") : (" + False + ")";
  }
  if (auto *BCO = dyn_cast<BinaryConditionalOperator>(E)) {
    std::string Common = MulleObjCRewrittenMessageArgument(Rewrite, BCO->getCommon(), Context);
    std::string False  = MulleObjCRewrittenMessageArgument(Rewrite, BCO->getFalseExpr(), Context);
    if (! Common.empty() && ! False.empty())
      return "(" + Common + ") ?: (" + False + ")";
  }

  S = Rewrite.getRewrittenText(
      MulleObjCSpellingRange(Rewrite, Arg->getSourceRange()));
  if( ! S.empty())
    return S;

  if( Arg->isNullPointerConstant( Context, Expr::NPC_ValueDependentIsNull))
    return "0";
  return S;
}
// @mulle-objc@ nil/NULL message argument <


// @mulle-objc@ emit-c: escape emitted C strings >
static std::string MulleObjCEscapeCString(StringRef Text) {
  std::string Out;
  Out.reserve(Text.size());
  for (char C : Text) {
    if (C == '\\' || C == '"')
      Out += '\\';
    Out += C;
  }
  return Out;
}
// @mulle-objc@ emit-c: escape emitted C strings <

// @mulle-objc@ emit-c: @defs() in expression types >
// @defs() in a cast or a macro body never appears as a declaration node. The
// textual spelling is identical in every form, so replace what the AST pass
// did not reach.
static void RewriteMulleObjCDefs(std::string &Text) {
  size_t Pos = 0;
  while ((Pos = Text.find("@defs", Pos)) != std::string::npos) {
    size_t P = Pos + 5;
    while (P < Text.size() && (Text[P] == ' ' || Text[P] == '\t'))
      ++P;
    if (P >= Text.size() || Text[P] != '(') {
      Pos += 5;
      continue;
    }
    ++P;
    while (P < Text.size() && (Text[P] == ' ' || Text[P] == '\t' ||
                               Text[P] == '\n' || Text[P] == '\r'))
      ++P;
    size_t NameStart = P;
    while (P < Text.size() &&
           (std::isalnum((unsigned char) Text[P]) || Text[P] == '_'))
      ++P;
    if (P == NameStart) {
      Pos += 5;
      continue;
    }
    std::string Name = Text.substr(NameStart, P - NameStart);
    while (P < Text.size() && (Text[P] == ' ' || Text[P] == '\t'))
      ++P;
    if (P >= Text.size() || Text[P] != ')') {
      Pos += 5;
      continue;
    }
    ++P;
    std::string Replacement = "OBJC_CLASS_" + Name + "_IVARS";
    Text.replace(Pos, P - Pos, Replacement);
    Pos += Replacement.size();
  }
}
// @mulle-objc@ emit-c: @defs() in expression types <

// @mulle-objc@ inline header rewriting: insert after includes >
static size_t MulleObjCInsertAfterLastInclude(const std::string &Text) {
  size_t InsertAt = 0;
  size_t Pos      = 0;
  while (Pos < Text.size()) {
    size_t LineEnd = Text.find('\n', Pos);
    if (LineEnd == std::string::npos)
      LineEnd = Text.size();
    size_t First = Text.find_first_not_of(" \t", Pos);
    if (First != std::string::npos && First < LineEnd && Text[First] == '#') {
      size_t Keyword = First + 1;
      while (Keyword < LineEnd &&
             (Text[Keyword] == ' ' || Text[Keyword] == '\t'))
        ++Keyword;
      size_t Length = 0;
      if (Text.compare(Keyword, 7, "include") == 0)
        Length = 7;
      else if (Text.compare(Keyword, 6, "import") == 0)
        Length = 6;
      if (Length) {
        size_t After = Keyword + Length;
        if (After == LineEnd ||
            !(std::isalnum((unsigned char) Text[After]) || Text[After] == '_'))
          InsertAt = (LineEnd < Text.size()) ? LineEnd + 1 : LineEnd;
      }
    }
    Pos = (LineEnd < Text.size()) ? LineEnd + 1 : Text.size();
  }
  return InsertAt;
}
// @mulle-objc@ inline header rewriting: insert after includes <


// @mulle-objc@ emit-c: nested ObjC types in function pointers >
static bool MulleObjCTypeNeedsRewrite(QualType T);
// @mulle-objc@ emit-c: nested ObjC types in function pointers <

class RewriteMulleObjC : public ASTConsumer {
  Rewriter                    Rewrite;
  DiagnosticsEngine          &Diags;
  const LangOptions          &LangOpts;
  Preprocessor               &PP;
  ASTContext                 *Context = nullptr;
  SourceManager              *SM      = nullptr;
  std::unique_ptr<raw_ostream> OutFile;
  std::string                 InFileName;
  bool                        InMethod = false;
  ObjCMethodDecl             *CurrentMethod = nullptr;
  ObjCInterfaceDecl          *CurrentClass = nullptr;
  unsigned                    TryCount = 0;
  unsigned                    NSStringCount = 0;
  std::string                 NSStringDefs;
  std::vector<std::string>    NSStringPtrs;
  std::vector<ObjCImplementationDecl *> LoadClasses;
  std::vector<ObjCCategoryImplDecl *>   LoadCategories;
  std::set<std::string>       EmittedIvarStructs;
  // @mulle-objc@ emit-c: class names used as C types >
  std::set<std::string>       KnownClasses;
  std::set<std::string>       NeededClassTypes;
  // @mulle-objc@ emit-c: class names used as C types <
  // @mulle-objc@ emit-c: type loc replacement dedup >
  std::set<std::pair<unsigned, unsigned>> RewrittenTypeRanges;
  // @mulle-objc@ emit-c: type loc replacement dedup <
  struct SuperEntry { uint32_t superid; std::string name; uint32_t classid; uint32_t methodid; };
  std::vector<SuperEntry>     LoadSupers; // collected [super msg] calls
  bool                        HasObjCContent = false; // any ObjC seen?
  // @mulle-objc@ inline header rewriting >
  std::vector<ImportEntry>    Imports;   // #import directives from main file
  std::set<FileID>            ImportedFIDs; // all files reached through #import
  // @mulle-objc@ emit-c: macro argument replacements >
  std::set<std::pair<unsigned, unsigned>> RewrittenMacroRanges;
  // @mulle-objc@ emit-c: macro argument replacements <
  // @mulle-objc@ inline header rewriting <
  // @mulle-objc@ autoreleasepool rewrite >
  bool                        NeedsAutoreleasePool = false;
  // @mulle-objc@ autoreleasepool rewrite <
  // @mulle-objc@ emit-c: @synchronized and literal expressions >
  bool                        NeedsSynchronized = false;
  // @mulle-objc@ emit-c: @synchronized and literal expressions <

public:
  RewriteMulleObjC(const std::string &InFile,
                   std::unique_ptr<raw_ostream> OS,
                   DiagnosticsEngine &Diags,
                   const LangOptions &LOpts,
                   bool /*SilenceRewriteMacroWarning*/,
                   Preprocessor &PP)
      : Diags(Diags), LangOpts(LOpts), PP(PP),
        OutFile(std::move(OS)), InFileName(InFile) {}

  void Initialize(ASTContext &Ctx) override {
    Context = &Ctx;
    SM      = &Ctx.getSourceManager();
    Rewrite.setSourceMgr(*SM, LangOpts);
    // @mulle-objc@ inline header rewriting >
    PP.addPPCallbacks(std::make_unique<MulleImportTracker>(
        *SM, Diags, SM->getMainFileID(), Imports, ImportedFIDs));
    // @mulle-objc@ inline header rewriting <
    // @mulle-objc@ dependency directive in macro bodies >
    PP.addPPCallbacks(std::make_unique<MulleDependencyMacroRewriter>(
        *SM, Rewrite));
    // @mulle-objc@ dependency directive in macro bodies <
  }

  bool HandleTopLevelDecl(DeclGroupRef D) override {
    for (Decl *I : D)
      HandleTopLevelSingleDecl(I);
    return true;
  }

  void HandleTranslationUnit(ASTContext &C) override {
    if (Diags.hasErrorOccurred())
      return;

    std::string Result;
    if (const RewriteBuffer *Buf =
            Rewrite.getRewriteBufferFor(SM->getMainFileID()))
      Result = std::string(Buf->begin(), Buf->end());
    else
      Result = SM->getBufferData(SM->getMainFileID()).str();

    // Prepend TPS/FCS/TAO defines at the very top of the output so the C
    // output is self-contained regardless of whether the runtime header is
    // included directly or transitively via a user header.
    // Mirror the actual lang options. The #ifndef guards make this safe to
    // emit unconditionally.
    // @mulle-objc@ emit correct TPS/FCS/TAO based on lang options >
    {
      // __OBJC__ is deliberately not defined: GCC's C headers change
      // declarations when it is set. GCC also rejects the clang-only
      // mulle_confined_loop attribute that __MULLE_OBJC__ turns on.
      std::string objc = "#ifndef __MULLE_OBJC__\n# define __MULLE_OBJC__ 1\n#endif\n"
                         "#if defined( __GNUC__) && ! defined( __clang__)\n"
                         "# ifndef MULLE_OBJC_NO_CONFINED_LOOP\n"
                         "#  define MULLE_OBJC_NO_CONFINED_LOOP 1\n"
                         "# endif\n"
                         "#endif\n";
      std::string tps = LangOpts.ObjCDisableTaggedPointers
          ? "#ifndef __MULLE_OBJC_NO_TPS__\n# define __MULLE_OBJC_NO_TPS__\n#endif\n"
          : "#ifndef __MULLE_OBJC_TPS__\n# define __MULLE_OBJC_TPS__\n#endif\n";
      std::string fcs = LangOpts.ObjCDisableFastCalls
          ? "#ifndef __MULLE_OBJC_NO_FCS__\n# define __MULLE_OBJC_NO_FCS__\n#endif\n"
          : "#ifndef __MULLE_OBJC_FCS__\n# define __MULLE_OBJC_FCS__\n#endif\n";
      std::string tao = LangOpts.ObjCEnableThreadAffineObjects
          ? "#ifndef __MULLE_OBJC_TAO__\n# define __MULLE_OBJC_TAO__\n#endif\n"
          : "#ifndef __MULLE_OBJC_NO_TAO__\n# define __MULLE_OBJC_NO_TAO__\n#endif\n";
      Result.insert(0, objc + tps + fcs + tao);
    }
    // @mulle-objc@ emit correct TPS/FCS/TAO based on lang options <

    // Strip ARC ownership qualifiers — not valid in plain C.
    for (const char *kw : {"__unsafe_unretained ", "__strong ", "__weak ", "__autoreleasing "}) {
      std::string s(kw);
      size_t p = 0;
      while ((p = Result.find(s, p)) != std::string::npos)
        Result.erase(p, s.size());
    }
    // Replace any remaining bare `id ` type uses (e.g. after stripping __unsafe_unretained)
    // Only replace `id ` when preceded by whitespace/newline (i.e. used as a type).
    {
      size_t p = 0;
      while ((p = Result.find("id ", p)) != std::string::npos) {
        bool atWordBoundary = (p == 0 || (!isalnum((unsigned char)Result[p-1]) && Result[p-1] != '_'));
        if (atWordBoundary)
          Result.replace(p, 3, "void *");
        else
          p += 3;
      }
    }

    if (!NSStringDefs.empty()) {
      // Insert static NSConstantString globals after the last include/import.
      Result.insert(MulleObjCInsertAfterLastInclude(Result), NSStringDefs);
    }


    // Insert call-function macros after the last #include — only if ObjC was used.
    // These select inline vs non-inline variants based on optimization level,
    // mirroring CGObjCMulleRuntime's INLINE_CALL_LEVEL logic.
    if (HasObjCContent) {
      // @mulle-objc@ full 5-level inline support + forceLevel emits direct calls >
      unsigned forceLevel = LangOpts.ObjCInlineMethodCalls;
      std::string macros;

      if (forceLevel != 0) {
        // Level known at rewrite time — emit direct calls, no macro needed.
        struct { const char *call, *callSuper, *lookup; } fns[] = {
          { "mulle_objc_object_call",
            "mulle_objc_object_call_super",
            "mulle_objc_global_lookup_infraclass_nofail" },           // 1: none
          { "mulle_objc_object_call_inline_minimal",
            "mulle_objc_object_call_super_inline",
            "mulle_objc_global_lookup_infraclass_nofail" },           // 2: minimal
          { "mulle_objc_object_call_inline_partial",
            "mulle_objc_object_call_super_inline_partial",
            "mulle_objc_global_lookup_infraclass_inline_nofail" },    // 3: partial
          { "mulle_objc_object_call_inline",
            "mulle_objc_object_call_super_inline",
            "mulle_objc_global_lookup_infraclass_inline_nofail" },    // 4: default
          { "mulle_objc_object_call_inline_full",
            "mulle_objc_object_call_super_inline_full",
            "mulle_objc_global_lookup_infraclass_inline_nofail" },    // 5: full
        };
        unsigned idx = (forceLevel < 1 ? 0 : forceLevel > 5 ? 4 : forceLevel - 1);
        macros =
          std::string("#define mulle_objc_object_call_c(obj,sel,param)            ") + fns[idx].call        + "(obj,sel,param)\n"
                     "#define mulle_objc_object_call_super_c(obj,sel,param,sid)  "  + fns[idx].callSuper   + "(obj,sel,param,sid)\n"
                     "#define mulle_objc_lookup_class_c(u,cid)            "  + fns[idx].lookup      + "(u,cid)\n";
      } else {
        // Level unknown — defer to downstream C compiler via __MULLE_OBJC_INLINE_METHOD_CALLS__.
        macros =
          "#ifndef __MULLE_OBJC_INLINE_METHOD_CALLS__\n"
          "# ifdef __OPTIMIZE_SIZE__\n"
          "#  define __MULLE_OBJC_INLINE_METHOD_CALLS__ 2\n"
          "# elif defined(__OPTIMIZE__)\n"
          "#  define __MULLE_OBJC_INLINE_METHOD_CALLS__ 4\n"
          "# else\n"
          "#  define __MULLE_OBJC_INLINE_METHOD_CALLS__ 1\n"
          "# endif\n"
          "#endif\n"
          "#if __MULLE_OBJC_INLINE_METHOD_CALLS__ <= 1\n"
          "# define mulle_objc_object_call_c(obj,sel,param)            mulle_objc_object_call(obj,sel,param)\n"
          "# define mulle_objc_object_call_super_c(obj,sel,param,sid)  mulle_objc_object_call_super(obj,sel,param,sid)\n"
          "# define mulle_objc_lookup_class_c(u,cid)            mulle_objc_global_lookup_infraclass_nofail(u,cid)\n"
          "#elif __MULLE_OBJC_INLINE_METHOD_CALLS__ == 2\n"
          "# define mulle_objc_object_call_c(obj,sel,param)            mulle_objc_object_call_inline_minimal(obj,sel,param)\n"
          "# define mulle_objc_object_call_super_c(obj,sel,param,sid)  mulle_objc_object_call_super_inline(obj,sel,param,sid)\n"
          "# define mulle_objc_lookup_class_c(u,cid)            mulle_objc_global_lookup_infraclass_nofail(u,cid)\n"
          "#elif __MULLE_OBJC_INLINE_METHOD_CALLS__ == 3\n"
          "# define mulle_objc_object_call_c(obj,sel,param)            mulle_objc_object_call_inline_partial(obj,sel,param)\n"
          "# define mulle_objc_object_call_super_c(obj,sel,param,sid)  mulle_objc_object_call_super_inline_partial(obj,sel,param,sid)\n"
          "# define mulle_objc_lookup_class_c(u,cid)            mulle_objc_global_lookup_infraclass_inline_nofail(u,cid)\n"
          "#elif __MULLE_OBJC_INLINE_METHOD_CALLS__ == 4\n"
          "# define mulle_objc_object_call_c(obj,sel,param)            mulle_objc_object_call_inline(obj,sel,param)\n"
          "# define mulle_objc_object_call_super_c(obj,sel,param,sid)  mulle_objc_object_call_super_inline(obj,sel,param,sid)\n"
          "# define mulle_objc_lookup_class_c(u,cid)            mulle_objc_global_lookup_infraclass_inline_nofail(u,cid)\n"
          "#else\n"
          "# define mulle_objc_object_call_c(obj,sel,param)            mulle_objc_object_call_inline_full(obj,sel,param)\n"
          "# define mulle_objc_object_call_super_c(obj,sel,param,sid)  mulle_objc_object_call_super_inline_full(obj,sel,param,sid)\n"
          "# define mulle_objc_lookup_class_c(u,cid)            mulle_objc_global_lookup_infraclass_inline_nofail(u,cid)\n"
          "#endif\n";
      }
      // @mulle-objc@ full 5-level inline support + forceLevel emits direct calls <

      // @mulle-objc@ --mulle-objc-portable-call: include metaabi-call header >
      if (LangOpts.ObjCPortableCall)
        macros = "#include <mulle-objc-runtime/mulle-metaabi-call.h>\n" + macros;
      // @mulle-objc@ --mulle-objc-portable-call: include metaabi-call header <

      // Put the call macros before any spliced header that may use them.
      Result.insert(0, macros);
    }

    // @mulle-objc@ inline header rewriting >
    // Recursively splice #import lines with rewritten header content.
    // Done AFTER all post-processing so macros/TPS are only in the main file.
    if (!Imports.empty()) {
      std::function<const ImportEntry *(FileID,
                                         const std::vector<ImportEntry> &)>
      FindImport = [&](FileID FID,
                       const std::vector<ImportEntry> &Entries)
                       -> const ImportEntry * {
        for (const auto &entry : Entries) {
          if (entry.FID == FID)
            return &entry;
          if (const ImportEntry *found = FindImport(FID, entry.Children))
            return found;
        }
        return nullptr;
      };
      // @mulle-objc@ inline header rewriting: splice each file once >
      std::set<FileID> SplicedFIDs;
      // @mulle-objc@ inline header rewriting: splice each file once <
      std::function<std::string(const std::string &, const std::vector<ImportEntry> &)>
      SpliceImports = [&](const std::string &Text,
                          const std::vector<ImportEntry> &Entries) -> std::string
      {
        std::string Spliced;
        Spliced.reserve(Text.size() * 2);
        size_t pos = 0;
        // Preprocessor directives may have whitespace after '#', as in
        // "#  import". Only accept '#' as the first non-whitespace on a line.
        auto FindImportDirective = [](const std::string &T,
                                      size_t From) -> size_t {
          size_t Hash = From;
          while ((Hash = T.find('#', Hash)) != std::string::npos) {
            size_t LineStart = T.rfind('\n', Hash);
            LineStart = (LineStart == std::string::npos) ? 0 : LineStart + 1;
            if (T.find_first_not_of(" \t", LineStart) != Hash) {
              ++Hash;
              continue;
            }
            size_t Keyword = Hash + 1;
            while (Keyword < T.size() &&
                   (T[Keyword] == ' ' || T[Keyword] == '\t'))
              ++Keyword;
            if (T.compare(Keyword, 6, "import") == 0) {
              size_t After = Keyword + 6;
              if (After == T.size() ||
                  !(std::isalnum((unsigned char) T[After]) || T[After] == '_'))
                return Hash;
            }
            ++Hash;
          }
          return std::string::npos;
        };
        while (pos < Text.size()) {
          size_t imp = FindImportDirective(Text, pos);
          if (imp == std::string::npos) {
            Spliced.append(Text, pos, std::string::npos);
            break;
          }
          Spliced.append(Text, pos, imp - pos);
          size_t lineEnd = Text.find('\n', imp);
          if (lineEnd == std::string::npos) lineEnd = Text.size();
          std::string line = Text.substr(imp, lineEnd - imp);
          const ImportEntry *IE = nullptr;
          for (const auto &entry : Entries) {
            std::string fname = llvm::sys::path::filename(entry.FilePath).str();
            if (line.find(fname) != std::string::npos) { IE = &entry; break; }
          }
          if (IE) {
            // Repeated #imports have no child list of their own. Reuse the
            // original entry's children so nested imports stay inlined too.
            if (IE->Children.empty()) {
              if (const ImportEntry *Original = FindImport(IE->FID, Imports))
                IE = Original;
            }
            // #import is idempotent: later occurrences splice nothing.
            if (!SplicedFIDs.insert(IE->FID).second) {
              pos = (lineEnd < Text.size()) ? lineEnd + 1 : Text.size();
              continue;
            }
            StringRef raw = SM->getBufferData(IE->FID);
            // Check for #pragma pack
            size_t PragmaPack =
                MulleFindPragmaPackDirective(IE->FID, raw, *SM, LangOpts);
            if (PragmaPack != StringRef::npos) {
              SourceLocation Loc =
                  SM->getLocForStartOfFile(IE->FID).getLocWithOffset(PragmaPack);
              Diags.Report(Loc, Diags.getCustomDiagID(
                  DiagnosticsEngine::Error,
                  "--mulle-objc-emit-c: #pragma pack in #import'd header '%0' "
                  "is not supported; move struct definitions to a #include'd header"))
                  << llvm::sys::path::filename(IE->FilePath);
            }
            // @mulle-objc@ conditional compilation check >
            // Check for #if/#ifdef/#ifndef around ObjC declarations.
            // A standard include guard (#ifndef FOO_H / #define FOO_H / ... / #endif
            // wrapping the whole file) is exempted.
            if (raw.find("@interface") != StringRef::npos ||
                raw.find("@protocol")  != StringRef::npos ||
                raw.find("@class")     != StringRef::npos) {
              // Has ObjC — check for non-guard conditionals
              bool hasConditional = false;
              size_t p = 0;
              while ((p = raw.find("#if", p)) != StringRef::npos) {
                // Skip if it's the include guard: #ifndef at start of file
                // followed immediately by #define on next line
                bool isGuard = false;
                if (raw.substr(p, 7) == "#ifndef") {
                  // Check if this is at the very start (ignoring whitespace/comments)
                  StringRef before = raw.substr(0, p);
                  if (before.find_first_not_of(" \t\r\n") == StringRef::npos) {
                    // Find the next non-empty line
                    size_t nl = raw.find('\n', p);
                    if (nl != StringRef::npos) {
                      size_t next = raw.find_first_not_of(" \t", nl + 1);
                      if (next != StringRef::npos && raw.substr(next, 7) == "#define")
                        isGuard = true;
                    }
                  }
                }
                if (!isGuard) { hasConditional = true; break; }
                p += 7;
              }
              if (hasConditional) {
                Diags.Report(IE->HashLoc, Diags.getCustomDiagID(
                    DiagnosticsEngine::Warning,
                    "--mulle-objc-emit-c: conditional compilation around ObjC "
                    "declarations in #import'd header '%0'; output may differ "
                    "if compiled with different preprocessor flags"))
                    << llvm::sys::path::filename(IE->FilePath);
              }
            }
            // @mulle-objc@ conditional compilation check <
            {
              const RewriteBuffer &HBuf = Rewrite.getEditBuffer(IE->FID);
              std::string HContent(HBuf.begin(), HBuf.end());
              HContent = SpliceImports(HContent, IE->Children);
              // @mulle-objc@ spliced headers keep header warning semantics >
              // The spliced text is now part of the main file, where clang
              // diagnoses unused file-scoped functions. Inside a real header
              // it would not, because static inline helpers (and plain static
              // ones) are commonly defined there for only some includers.
              // Restore header semantics for the duration of the splice.
              Spliced.append(
                  "#if defined( __clang__)\n"
                  "# pragma clang diagnostic push\n"
                  "# pragma clang diagnostic ignored \"-Wunused-function\"\n"
                  "#endif\n");
              Spliced.append(HContent);
              Spliced.append(
                  "\n#if defined( __clang__)\n"
                  "# pragma clang diagnostic pop\n"
                  "#endif\n");
            }
          }
          pos = (lineEnd < Text.size()) ? lineEnd + 1 : Text.size();
        }
        return Spliced;
      };
      Result = SpliceImports(Result, Imports);
    }
    // @mulle-objc@ inline header rewriting <
    // @mulle-objc@ fast enumeration ABI >
    // Use a compiler-private state type. The public NSFastEnumerationState is
    // owned by Foundation headers; emitting a fallback typedef would collide
    // with any existing definition.
    if (Result.find("mulle_objc_enumeration_mutation") != std::string::npos) {
      std::string Block =
        "#include <mulle-objc-runtime/mulle-objc-fastenumeration.h>\n"
        "#include <stdint.h>\n"
        "struct __objcFastEnumerationState\n"
        "{\n"
        "   uintptr_t   state;\n"
        "   void       **itemsPtr;\n"
        "   uintptr_t  *mutationsPtr;\n"
        "   uintptr_t   extra[ 5];\n"
        "};\n";
      Result.insert(MulleObjCInsertAfterLastInclude(Result), Block);
    }
    // @mulle-objc@ fast enumeration ABI <
    // @mulle-objc@ autoreleasepool rewrite >
    // Match CodeGen: declare the runtime entry point before its first use.
    // Do not duplicate pool structures or the static inline body. If a
    // spliced header already declares it, mirror that declaration's linkage
    // and types; duplicate function declarations are harmless.
    if (NeedsAutoreleasePool) {
      FunctionDecl *PushDecl = nullptr;
      if (Context) {
        DeclarationName Name(
            &Context->Idents.get("_MulleAutoreleasePoolPush"));
        for (Decl *D : Context->getTranslationUnitDecl()->lookup(Name))
          if (auto *FD = dyn_cast<FunctionDecl>(D)) {
            PushDecl = FD;
            break;
          }
      }

      std::string Prefix;
      std::string Proto;
      if (PushDecl) {
        if (auto *OPT = PushDecl->getReturnType()->getAs<ObjCObjectPointerType>())
          if (auto *ID = OPT->getInterfaceDecl()) {
            std::string Class = ID->getNameAsString();
            Prefix += "#ifndef OBJC_CLASS_" + Class + "_DEFINED\n"
                      "#define OBJC_CLASS_" + Class + "_DEFINED\n"
                      "typedef struct OBJC_CLASS_" + Class + " OBJC_CLASS_" +
                      Class + ";\n"
                      "#endif\n";
          }
        Proto = PushDecl->isStatic() ? "static " : "extern ";
        Proto += PrintType(PushDecl->getReturnType())
               + " _MulleAutoreleasePoolPush(";
        bool First = true;
        for (const ParmVarDecl *P : PushDecl->parameters()) {
          if (!First)
            Proto += ", ";
          Proto += PrintType(P->getType());
          First = false;
        }
        if (PushDecl->isVariadic()) {
          if (!First)
            Proto += ", ";
          Proto += "...";
        }
        Proto += ");\n";
      } else
        Proto = "extern void *_MulleAutoreleasePoolPush( mulle_objc_universeid_t);\n";

      size_t InsertAt = 0;
      size_t RT = Result.find("mulle-objc-runtime.h");
      if (RT != std::string::npos) {
        size_t LineEnd = Result.find('\n', RT);
        InsertAt = (LineEnd == std::string::npos) ? Result.size() : LineEnd + 1;
      } else
        InsertAt = MulleObjCInsertAfterLastInclude(Result);
      Result.insert(InsertAt, Prefix + Proto);
    }
    // @mulle-objc@ autoreleasepool rewrite <
    // @mulle-objc@ class/mixin type declarations before use >
    // Type references are rewritten to OBJC_CLASS_<name>, but a @mixin
    // definition is represented as an ObjCProtocolDecl and emits no C. Spliced
    // headers can also use a class before its interface/implementation appears.
    // Forward-declare every referenced class-like type before any content.
    if (!NeededClassTypes.empty() || NeedsSynchronized) {
      std::string Prelude;
      for (const std::string &Name : NeededClassTypes) {
        Prelude += "#ifndef OBJC_CLASS_" + Name + "_DEFINED\n"
                   "#define OBJC_CLASS_" + Name + "_DEFINED\n"
                   "typedef struct OBJC_CLASS_" + Name + " OBJC_CLASS_" +
                   Name + ";\n"
                   "#endif\n";
      }
      if (NeedsSynchronized)
        Prelude += "extern int mulle_objc_sync_enter( void *);\n"
                   "extern int mulle_objc_sync_exit( void *);\n";
      Result.insert(0, Prelude);
    }
    // @mulle-objc@ class/mixin type declarations before use <
    // @mulle-objc@ emit-c selective macro expansion pragmas >
    MulleStripMacroPragmas(Result);
    // @mulle-objc@ emit-c selective macro expansion pragmas <
    RewriteMulleObjCDefs(Result);

    *OutFile << Result;

    // Emit load info and constructor
    std::string Load;
    llvm::raw_string_ostream LOS(Load);

    std::string ClassListStr = EmitLoadClassList();
    if (!ClassListStr.empty())
      LOS << ClassListStr;

    std::string MixinListStr = EmitLoadMixinList();
    if (!MixinListStr.empty())
      LOS << MixinListStr;

    std::string CatListStr = EmitLoadCategoryList();
    if (!CatListStr.empty())
      LOS << CatListStr;

    std::string HashNameStr = EmitHashNameList();
    if (!HashNameStr.empty())
      LOS << HashNameStr;

    if (!NSStringPtrs.empty()) {
      LOS << "\nstatic struct {\n"
          << "   unsigned int n_loadstrings;\n"
          << "   struct _mulle_objc_object *loadstrings[" << NSStringPtrs.size() << "];\n"
          << "} OBJC_STATICINSTANCE_LOADS __attribute__((used, section(\".data.objc.objc_load_info\"))) = {\n"
          << "   " << NSStringPtrs.size() << ",\n   {";
      for (unsigned i = 0; i < NSStringPtrs.size(); ++i) {
        if (i) LOS << ",";
        LOS << "\n      " << NSStringPtrs[i];
      }
      LOS << "\n   }\n};\n";
    }

    if (!LoadSupers.empty()) {
      LOS << "\nstatic struct {\n"
          << "  unsigned int n_supers;\n"
          << "  struct _mulle_objc_super supers[" << LoadSupers.size() << "];\n"
          << "} OBJC_SUPER_LOADS __attribute__((used, section(\".data.objc.objc_load_info\"))) =\n{\n"
          << "   .n_supers = " << LoadSupers.size() << ",\n"
          << "   .supers   =\n   {\n";
      for (auto &SE : LoadSupers) {
        LOS << "      { .superid  = (mulle_objc_superid_t) 0x";
        LOS.write_hex(SE.superid);
        LOS << "U,\n        .name     = \"" << SE.name << "\",\n"
            << "        .classid  = (mulle_objc_classid_t) 0x";
        LOS.write_hex(SE.classid);
        LOS << "U,\n        .methodid = (mulle_objc_methodid_t) 0x";
        LOS.write_hex(SE.methodid);
        LOS << "UL },\n";
      }
      LOS << "   }\n};\n";
    }

    if (HasObjCContent) {
    LOS << "\nstatic struct _mulle_objc_loadinfo OBJC_IMAGE_INFO"
        << " __attribute__((used, section(\".data.objc.objc_load_info\"))) =\n{\n"
        << "   .version =\n   {\n"
        << "      .load      = MULLE_OBJC_RUNTIME_LOAD_VERSION,\n"
        << "      .runtime   = MULLE_OBJC_RUNTIME_VERSION,\n"
        << "      .foundation = 0,\n"
        << "      .user      = 0,\n"
        << "      .bits      = 0\n"
        << "                   | 0x40 /* _mulle_objc_loadinfo_propertylist_sorted */\n";
    if (LangOpts.ObjCAllocsAutoreleasedObjects)
      LOS << "                   | _mulle_objc_loadinfo_aaomode\n";
    if (LangOpts.ObjCUTF8Strings)
      LOS << "                   | _mulle_objc_loadinfo_utf8_strings\n";
    {
      unsigned forceLevel = LangOpts.ObjCInlineMethodCalls;
      if (forceLevel) {
        unsigned level = forceLevel < 1 ? 0 : forceLevel > 5 ? 4
                                                             : forceLevel - 1;
        static const char *levels[] = { "none", "minimal", "partial",
                                        "default", "full" };
        if (level)
          LOS << "                   | _mulle_objc_loadinfo_inlinelevel_"
              << levels[level] << "\n";
      } else {
        LOS << "#if __MULLE_OBJC_INLINE_METHOD_CALLS__ <= 1\n"
            << "                   | _mulle_objc_loadinfo_inlinelevel_none\n"
            << "#elif __MULLE_OBJC_INLINE_METHOD_CALLS__ == 2\n"
            << "                   | _mulle_objc_loadinfo_inlinelevel_minimal\n"
            << "#elif __MULLE_OBJC_INLINE_METHOD_CALLS__ == 3\n"
            << "                   | _mulle_objc_loadinfo_inlinelevel_partial\n"
            << "#elif __MULLE_OBJC_INLINE_METHOD_CALLS__ == 4\n"
            << "                   | _mulle_objc_loadinfo_inlinelevel_default\n"
            << "#else\n"
            << "                   | _mulle_objc_loadinfo_inlinelevel_full\n"
            << "#endif\n";
      }
    }
    LOS << "#ifdef __MULLE_OBJC_NO_TPS__\n"
        << "                   | _mulle_objc_loadinfo_notaggedptrs\n"
        << "#endif\n"
        << "#ifdef __MULLE_OBJC_NO_FCS__\n"
        << "                   | _mulle_objc_loadinfo_nofastcalls\n"
        << "#endif\n"
        << "#ifdef __MULLE_OBJC_TAO__\n"
        << "                   | _mulle_objc_loadinfo_threadaffineobjects\n"
        << "#endif\n"
        << "   },\n";
    // @mulle-objc@ loaduniverse >
    {
      std::string uname = LangOpts.ObjCUniverseName;
      if (uname.empty()) {
        LOS << "   .loaduniverse         = 0,\n";
      } else {
        uint32_t uid = MulleObjCUniqueIdHashForString(uname);
        LOS << "   .loaduniverse         = &(struct _mulle_objc_loaduniverse){\n"
            << "      .universeid   = (mulle_objc_universeid_t) 0x";
        LOS.write_hex(uid);
        LOS << "U,\n"
            << "      .universename = \"" << uname << "\"\n"
            << "   },\n";
      }
    }
    // @mulle-objc@ loaduniverse <
    {
    bool hasClasses         = !ClassListStr.empty();
    bool hasMixins = !MixinListStr.empty();
    bool hasCategories      = !LoadCategories.empty();
    LOS << "   .loadclasslist            = " << (hasClasses         ? "(struct _mulle_objc_loadclasslist *) &OBJC_CLASS_LOADS" : "0") << ",\n"
        << "   .loadmixinlist    = " << (hasMixins ? "(struct _mulle_objc_loadmixinlist *) &OBJC_MIXIN_LOADS" : "0") << ",\n"
        << "   .loadcategorylist         = " << (hasCategories      ? "(struct _mulle_objc_loadcategorylist *) &OBJC_CATEGORY_LOADS" : "0") << ",\n"
        << "   .loadsuperlist            = " << (LoadSupers.empty()     ? "0" : "(struct _mulle_objc_superlist *) &OBJC_SUPER_LOADS") << ",\n"
        << "   .loadstringlist           = " << (NSStringPtrs.empty()   ? "0" : "(struct _mulle_objc_loadstringlist *) &OBJC_STATICINSTANCE_LOADS") << ",\n"
        << "   .loadhashedstringlist     = " << ((hasClasses || hasMixins) ? "(struct _mulle_objc_loadhashedstringlist *) &OBJC_HASHNAME_LOADS" : "0") << ",\n"
        // @mulle-objc@ origin >
        << "#ifndef __OPTIMIZE__\n"
        << "   .origin               = (char *) __FILE__,\n"
        << "#endif\n"
        // @mulle-objc@ origin <
        << "};\n";
    }

    LOS << "\nstatic void __attribute__((constructor))\n"
           "__load_mulle_objc(void)\n"
           "{\n"
           "  mulle_objc_loadinfo_enqueue_nofail(&OBJC_IMAGE_INFO);\n"
           "}\n";
    } // HasObjCContent

    *OutFile << Load;
    OutFile->flush();
  }

private:
  void HandleTopLevelSingleDecl(Decl *D);
  void RewriteTypeLoc(TypeLoc TL);
  void RewriteStmt(Stmt *S);
  void RewriteDeclStmt(DeclStmt *S);
  void RewriteTryStmt(ObjCAtTryStmt *S);
  void RewriteThrowStmt(ObjCAtThrowStmt *S);
  // @mulle-objc@ autoreleasepool rewrite >
  void RewriteAutoreleasePoolStmt(ObjCAutoreleasePoolStmt *S);
  // @mulle-objc@ autoreleasepool rewrite <
  void RewriteForCollectionStmt(ObjCForCollectionStmt *S);
  // @mulle-objc@ emit-c: @synchronized and literal expressions >
  void RewriteSynchronizedStmt(ObjCAtSynchronizedStmt *S);
  void RewriteBoxedExpr(ObjCBoxedExpr *E);
  void RewriteObjCArrayLiteral(ObjCArrayLiteral *E);
  void RewriteObjCDictionaryLiteral(ObjCDictionaryLiteral *E);
  std::string EmitClassMessageCall(ObjCMethodDecl *M, QualType ResultTy,
                                   const std::vector<std::string> &ArgTexts,
                                   const std::vector<QualType> &ArgTypes,
                                   const std::string &Prelude);
  // @mulle-objc@ emit-c: @synchronized and literal expressions <
  void RewriteInterfaceDecl(ObjCInterfaceDecl *D);
  // @mulle-objc@ emit-c: class names used as C types >
  void AppendInterfaceCExtras(ObjCInterfaceDecl *D, std::string &Out);
  void RewriteClassNameTokens(std::string &Text);
  void EmitImplementationCPrototypes(Decl *D, SourceRange IR);
  // @mulle-objc@ dependency directive >
  void EmitDependencyStub(ObjCImplDecl *D, SourceLocation InsertAt);
  void EraseDependencyDirectives(ObjCImplDecl *D);
  // @mulle-objc@ dependency directive <
  // @mulle-objc@ emit-c: class names used as C types <
  void RewriteForwardClassDecl(ObjCInterfaceDecl *D);
  void RewriteImplementationDecl(ObjCImplementationDecl *D);
  void RewriteMethodDecl(ObjCMethodDecl *M, const ObjCContainerDecl *CD);
  void RewriteCategoryDecl(ObjCCategoryDecl *D);
  void RewriteCategoryImplDecl(ObjCCategoryImplDecl *D);
  void RewriteProtocolDecl(ObjCProtocolDecl *D);

  // Helpers
  std::string MethodCName(const ObjCMethodDecl *M, const ObjCContainerDecl *CD);
  uint32_t    MethodBits(const ObjCMethodDecl *M);
  std::string PrintType(QualType T);
  // @mulle-objc@ emit-c: function pointer declarators >
  std::string PrintTypeDecl(QualType T, const std::string &Name);
  // @mulle-objc@ emit-c: function pointer declarators <
  std::string ObjCEncodeType(QualType T);
  // @mulle-objc@ class interface: class ivar access >
  uint64_t    ClassIvarOffset(const ObjCInterfaceDecl *ClassInterface,
                              const ObjCIvarDecl *Ivar);
  // @mulle-objc@ class interface: class ivar access <

  // ObjC expression/statement handlers
  void RewriteReturnStmt(ReturnStmt *S);
  void RewriteMessageExpr(ObjCMessageExpr *E);
  std::string EmitLoadClassList();
  // @mulle-objc@ emit-c: protocol list order >
  std::string EmitProtocolList(const ObjCProtocolList &Protos);
  // @mulle-objc@ emit-c: protocol list order <
  // @mulle-objc@ emit-c: property list order >
  std::string EmitPropertyList(
      const SmallVectorImpl<ObjCPropertyDecl *> &Props,
      const Decl *Container);
  // @mulle-objc@ emit-c: property list order <
  std::string EmitLoadMixinList();
  std::string EmitLoadCategoryList();
  std::string EmitHashNameList();
  void RewriteStringLiteral(ObjCStringLiteral *E);
  void RewriteSelectorExpr(ObjCSelectorExpr *E);
  // @mulle-objc@ emit-c: @protocol() expression >
  void RewriteProtocolExpr(ObjCProtocolExpr *E);
  // @mulle-objc@ emit-c: @protocol() expression <
  void RewriteSignatureExpr(ObjCSignatureExpr *E); // @mulle-objc@
  // @mulle-objc@ @invocation >
  void RewriteInvocationExpr(ObjCInvocationExpr *E);
  // @mulle-objc@ @invocation <

  // Helper: replace source range with text
  void ReplaceText(SourceRange R, StringRef Text, bool AllowMacroBody = false) {
    SourceLocation Begin = R.getBegin();
    SourceLocation End   = R.getEnd();
    // An expression inside a macro argument has an expansion range that may
    // collapse to the macro call. Replace the spelling range instead, and
    // handle the same spelling range only once when a macro reuses an arg.
    bool BeginMacro = Begin.isValid() &&
        (SM->isMacroArgExpansion(Begin) || SM->isMacroBodyExpansion(Begin));
    bool EndMacro = End.isValid() &&
        (SM->isMacroArgExpansion(End) || SM->isMacroBodyExpansion(End));
    if (BeginMacro || EndMacro) {
      // An expression inside a macro argument has an expansion range that may
      // collapse to the macro call. Replace the spelling range instead, and
      // handle the same spelling range only once when a macro reuses an arg.
      // A macro body is shared, so rewriting its definition is safe as long as
      // the whole range lies in that one body. Mixed argument/body ranges are
      // not contiguous and are skipped.
      bool BeginArg  = Begin.isValid() && SM->isMacroArgExpansion(Begin);
      bool BeginBody = Begin.isValid() && SM->isMacroBodyExpansion(Begin);
      bool EndArg    = End.isValid() && SM->isMacroArgExpansion(End);
      bool EndBody   = End.isValid() && SM->isMacroBodyExpansion(End);
      if (BeginBody || EndBody) {
        if (!AllowMacroBody)
          return;
        if (!BeginBody || !EndBody)
          return;
        if (SM->getExpansionLoc(Begin) != SM->getExpansionLoc(End))
          return;
      } else if (BeginArg || EndArg) {
        if (!BeginArg || !EndArg)
          return;
      }
      SourceLocation SpellBegin = SM->getSpellingLoc(Begin);
      SourceLocation SpellEnd   = SM->getSpellingLoc(End);
      if (!SpellBegin.isValid() || !SpellEnd.isValid() ||
          SpellBegin > SpellEnd ||
          !SM->isWrittenInSameFile(SpellBegin, SpellEnd))
        return;
      auto Key = std::make_pair(SpellBegin.getRawEncoding(),
                                SpellEnd.getRawEncoding());
      if (!RewrittenMacroRanges.insert(Key).second)
        return;
      Begin = SpellBegin;
      End   = SpellEnd;
      R     = SourceRange(Begin, End);
    }
    Rewrite.ReplaceText(Begin, Rewrite.getRangeSize(R), Text);
  }

  // @mulle-objc@ emit-c: subclass-to-superclass pointer conversion >
  bool NeedsClassCast(QualType From, QualType To) const;
  void InsertClassCast(Expr *E, QualType To);
  // @mulle-objc@ emit-c: subclass-to-superclass pointer conversion <

  // Helper: insert TODO comment in place of an ObjC node
  void TodoComment(SourceRange R, StringRef NodeKind) {
    std::string S = "/* TODO: ";
    S += NodeKind;
    S += " */";
    ReplaceText(R, S);
  }
};

// ---------------------------------------------------------------------------
// Top-level dispatch
// ---------------------------------------------------------------------------

void RewriteMulleObjC::HandleTopLevelSingleDecl(Decl *D) {
  if (!D || D->isInvalidDecl()) return;
  // System headers that are #included stay verbatim and must not be rewritten.
  // A system header reached through #import is spliced into the output, though,
  // so its declarations have to be rewritten like any other imported header.
  FileID FID = SM->getFileID(D->getLocation());
  bool IsImported = FID.isValid() && ImportedFIDs.count(FID);
  if (SM->isInSystemHeader(D->getLocation()) && ! IsImported)
    return;

  // @mulle-objc@ inline header rewriting >
  bool isMainFile = (SM->getFileID(D->getLocation()) == SM->getMainFileID());
  // @implementation in a header is an error (would generate duplicate load structs)
  if (!isMainFile && D->getKind() == Decl::ObjCImplementation) {
    Diags.Report(D->getLocation(), Diags.getCustomDiagID(
        DiagnosticsEngine::Error,
        "--mulle-objc-emit-c: @implementation in imported header is not supported"));
    return;
  }
  // @mulle-objc@ inline header rewriting <

  switch (D->getKind()) {
  case Decl::ObjCInterface: {
    auto *ID = cast<ObjCInterfaceDecl>(D);
    if (ID->isThisDeclarationADefinition())
      RewriteInterfaceDecl(ID);
    else
      RewriteForwardClassDecl(ID);  // @class Foo;
    break;
  }
  case Decl::ObjCImplementation:
    RewriteImplementationDecl(cast<ObjCImplementationDecl>(D));
    LoadClasses.push_back(cast<ObjCImplementationDecl>(D));
    HasObjCContent = true;
    break;
  case Decl::ObjCCategory:
    RewriteCategoryDecl(cast<ObjCCategoryDecl>(D));
    break;
  case Decl::ObjCCategoryImpl:
    RewriteCategoryImplDecl(cast<ObjCCategoryImplDecl>(D));
    break;
  case Decl::ObjCProtocol:
    RewriteProtocolDecl(cast<ObjCProtocolDecl>(D));
    break;
  case Decl::Function:
    if (auto *FD = cast<FunctionDecl>(D)) {
      // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef >
      // Function type covers return type and parameters.
      RewriteTypeLoc(FD->getFunctionTypeLoc());
      // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef <
      if (FD->isThisDeclarationADefinition() && FD->getBody())
        RewriteStmt(FD->getBody());
    }
    break;
  case Decl::Typedef:
    if (auto *TD = cast<TypedefDecl>(D))
      if (TypeSourceInfo *TSI = TD->getTypeSourceInfo())
        RewriteTypeLoc(TSI->getTypeLoc());
    break;
  case Decl::TypeAlias:
    if (auto *TAD = cast<TypeAliasDecl>(D))
      if (TypeSourceInfo *TSI = TAD->getTypeSourceInfo())
        RewriteTypeLoc(TSI->getTypeLoc());
    break;
  case Decl::Var:
    if (auto *VD = cast<VarDecl>(D)) {
      if (TypeSourceInfo *TSI = VD->getTypeSourceInfo())
        RewriteTypeLoc(TSI->getTypeLoc());
      if (VD->hasInit())
        RewriteStmt(VD->getInit());
    }
    break;
  case Decl::ObjCCompatibleAlias: {
    // @compatibility_alias Foo Bar  ->  typedef OBJC_CLASS_Bar OBJC_CLASS_Foo;
    // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef >
    auto *AD = cast<ObjCCompatibleAliasDecl>(D);
    std::string S = "typedef OBJC_CLASS_" + AD->getClassInterface()->getNameAsString()
                  + " OBJC_CLASS_" + AD->getNameAsString() + ";";
    // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef <
    // getBeginLoc() points to the alias name, not '@' — scan back
    const char *p = SM->getCharacterData(D->getBeginLoc());
    while (*p != '@') --p;
    const char *q = SM->getCharacterData(D->getBeginLoc());
    // scan forward past the original class name to ';'
    while (*q && *q != ';') ++q;
    if (*q == ';') ++q;
    SourceLocation AtLoc = D->getBeginLoc().getLocWithOffset(p - SM->getCharacterData(D->getBeginLoc()));
    Rewrite.ReplaceText(AtLoc, q - p, S);
    break;
  }
  // @mulle-objc@ dependency directive >
  case Decl::ObjCDependency: {
    // Erase file-scope @dependency directives only — impl-scope ones are
    // erased later in RewriteImplementationDecl.
    auto *DD = cast<ObjCDependencyDecl>(D);
    if (!DD->getDeclContext()->isFileContext()) break;
    SourceLocation AtLoc = DD->getAtLoc();
    if (AtLoc.isInvalid()) break;
    // Scan raw buffer from ClassName forward to find ';', handles ClassName(Cat);
    const char *p = SM->getCharacterData(DD->getLocation());
    while (*p && *p != ';') ++p;
    if (*p == ';') ++p;
    unsigned Len = (SM->getCharacterData(AtLoc) <= p)
        ? (unsigned)(p - SM->getCharacterData(AtLoc)) : 0;
    if (Len > 0)
      Rewrite.ReplaceText(AtLoc, Len, "");
    break;
  }
  // @mulle-objc@ dependency directive <
  case Decl::Record: {
    auto *RD = cast<RecordDecl>(D);
    if (!RD->isThisDeclarationADefinition()) break;
    for (auto *Field : RD->fields()) {
      if (TypeSourceInfo *TSI = Field->getTypeSourceInfo())
        RewriteTypeLoc(TSI->getTypeLoc());
      if (!isa<ObjCAtDefsFieldDecl>(Field)) continue;
      // Find @defs( in the source buffer near the record's opening brace
      SourceLocation LBrace = RD->getBraceRange().getBegin();
      if (LBrace.isInvalid()) break;
      const char *Buf = SM->getCharacterData(LBrace);
      // scan forward for '@defs('
      const char *p = Buf;
      while (*p && strncmp(p, "@defs(", 6) != 0) ++p;
      if (strncmp(p, "@defs(", 6) != 0) break;
      const char *nameStart = p + 6;
      while (*nameStart == ' ') ++nameStart;
      const char *nameEnd = nameStart;
      while (*nameEnd && *nameEnd != ')' && *nameEnd != ' ') ++nameEnd;
      std::string ClassName(nameStart, nameEnd - nameStart);
      const char *end = nameEnd;
      while (*end && *end != ')') ++end;
      if (*end == ')') ++end;
      SourceLocation DefsLoc = LBrace.getLocWithOffset(p - Buf);
      Rewrite.ReplaceText(DefsLoc, end - p, "OBJC_CLASS_" + ClassName + "_IVARS");
      break;
    }
    break;
  }
  default:
    break;
  }
}

// ---------------------------------------------------------------------------
// Statement/expression walker — recurse and rewrite ObjC nodes bottom-up
// ---------------------------------------------------------------------------

void RewriteMulleObjC::RewriteStmt(Stmt *S) {
  if (!S) return;

  // Recurse into children first (bottom-up)
  for (Stmt *Child : S->children())
    RewriteStmt(Child);

  // Now handle this node
  if (auto *E = dyn_cast<ObjCMessageExpr>(S))
    RewriteMessageExpr(E);
  else if (auto *E = dyn_cast<ObjCStringLiteral>(S))
    RewriteStringLiteral(E);
  else if (auto *E = dyn_cast<ObjCSelectorExpr>(S))
    RewriteSelectorExpr(E);
  // @mulle-objc@ emit-c: @protocol() expression >
  else if (auto *E = dyn_cast<ObjCProtocolExpr>(S))
    RewriteProtocolExpr(E);
  // @mulle-objc@ emit-c: @protocol() expression <
  // @mulle-objc@ @signature >
  else if (auto *E = dyn_cast<ObjCSignatureExpr>(S))
    RewriteSignatureExpr(E);
  // @mulle-objc@ @signature <
  // @mulle-objc@ @invocation >
  else if (auto *E = dyn_cast<ObjCInvocationExpr>(S))
    RewriteInvocationExpr(E);
  // @mulle-objc@ @invocation <
  else if (auto *RS = dyn_cast<ReturnStmt>(S))
    RewriteReturnStmt(RS);
  else if (auto *EE = dyn_cast<ObjCEncodeExpr>(S)) {
    std::string enc;
    Context->getObjCEncodingForType(EE->getEncodedType(), enc);
    ReplaceText(EE->getSourceRange(), "\"" + enc + "\"");
  }
  // @mulle-objc@ autoreleasepool rewrite >
  else if (auto *AP = dyn_cast<ObjCAutoreleasePoolStmt>(S))
    RewriteAutoreleasePoolStmt(AP);
  // @mulle-objc@ autoreleasepool rewrite <
  else if (auto *DS = dyn_cast<DeclStmt>(S))
    RewriteDeclStmt(DS);
  else if (auto *CE = dyn_cast<CallExpr>(S)) {
    // @mulle-objc@ emit-c: subclass-to-superclass pointer conversion >
    for (unsigned i = 0; i < CE->getNumArgs(); ++i) {
      Expr *Arg = CE->getArg(i);
      QualType ParamTy;
      if (auto *FD = CE->getDirectCallee())
        if (i < FD->getNumParams())
          ParamTy = FD->getParamDecl(i)->getType();
      if (!ParamTy.isNull())
        InsertClassCast(Arg, ParamTy);
    }
    // @mulle-objc@ emit-c: subclass-to-superclass pointer conversion <
  }
  else if (auto *BO = dyn_cast<BinaryOperator>(S)) {
    // @mulle-objc@ emit-c: subclass-to-superclass pointer conversion >
    if (BO->isAssignmentOp())
      InsertClassCast(BO->getRHS(), BO->getLHS()->getType());
    // @mulle-objc@ emit-c: subclass-to-superclass pointer conversion <
  }
  else if (auto *CE = dyn_cast<CStyleCastExpr>(S)) {
    QualType T = CE->getType();
    std::string CastStr;
    // Preserve the cast target type: a cast to an ObjC object pointer may be
    // dereferenced later (e.g. ((Foo *) x)->ivar), so void * is not enough.
    if (T->isObjCObjectPointerType() || T->isObjCIdType())
      CastStr = "(" + PrintType(T) + ")";
    else if (auto *PT = T->getAs<PointerType>()) {
      QualType Pointee = PT->getPointeeType();
      if (Pointee->isObjCObjectPointerType() || Pointee->isObjCIdType())
        CastStr = "(" + PrintType(T) + ")";
    }
    // @mulle-objc@ emit-c: nested ObjC types in function pointers >
    if (CastStr.empty() && MulleObjCTypeNeedsRewrite(T))
      CastStr = "(" + PrintType(T) + ")";
    // @mulle-objc@ emit-c: nested ObjC types in function pointers <
    if (!CastStr.empty()) {
      SourceRange TR = CE->getLParenLoc().isValid()
          ? SourceRange(CE->getLParenLoc(), CE->getRParenLoc())
          : SourceRange();
      if (TR.isValid())
        ReplaceText(TR, CastStr);
    }
  }
  else if (auto *TS = dyn_cast<ObjCAtTryStmt>(S))
    RewriteTryStmt(TS);
  else if (auto *TS = dyn_cast<ObjCAtThrowStmt>(S))
    RewriteThrowStmt(TS);
  else if (auto *FE = dyn_cast<ObjCForCollectionStmt>(S))
    RewriteForCollectionStmt(FE);
  // @mulle-objc@ emit-c: @synchronized and literal expressions >
  else if (auto *AV = dyn_cast<ObjCAvailabilityCheckExpr>(S)) {
    // MulleObjC targets have no Apple platform deployment target. The native
    // codegen folds @available(...) to true for this target as well.
    HasObjCContent = true;
    ReplaceText(AV->getSourceRange(), "1");
  }
  else if (auto *SS = dyn_cast<ObjCAtSynchronizedStmt>(S))
    RewriteSynchronizedStmt(SS);
  else if (auto *BE = dyn_cast<ObjCBoxedExpr>(S))
    RewriteBoxedExpr(BE);
  else if (auto *AL = dyn_cast<ObjCArrayLiteral>(S))
    RewriteObjCArrayLiteral(AL);
  else if (auto *DL = dyn_cast<ObjCDictionaryLiteral>(S))
    RewriteObjCDictionaryLiteral(DL);
  // @mulle-objc@ emit-c: @synchronized and literal expressions <
  else if (auto *IV = dyn_cast<ObjCIvarRefExpr>(S)) {
    // @mulle-objc@ class interface: class ivar access >
    if (InMethod && CurrentMethod && CurrentMethod->isClassMethod()) {
      ObjCInterfaceDecl *ClassInterface =
          CurrentMethod->getClassInterface()
              ? CurrentMethod->getClassInterface()->getClassInterfaceDecl()
              : nullptr;
      const ObjCIvarDecl *Ivar = IV->getDecl();
      if (ClassInterface && Ivar &&
          Ivar->getContainingInterface() == ClassInterface) {
        std::string TypeName = PrintType(Ivar->getType());
        uint64_t Offset = ClassIvarOffset(ClassInterface, Ivar);
        std::string R = "(*( " + TypeName +
            " *) ((char *) self + MULLE_OBJC_CLASSPAIR_IVAR_BASE + " +
            std::to_string(Offset) + "))";
        ReplaceText(IV->getSourceRange(), R);
        return;
      }
    }
    // @mulle-objc@ class interface: class ivar access <
    // Explicit bases (pool->_storage, self->_storage) are already valid C.
    if (!IV->isFreeIvar())
      return;
    // bare ivar access -> self->ivar
    std::string R = "self->" + IV->getDecl()->getNameAsString();
    ReplaceText(IV->getSourceRange(), R);
  }
}
// ObjC declaration implementations
// ---------------------------------------------------------------------------

void RewriteMulleObjC::RewriteForwardClassDecl(ObjCInterfaceDecl *D) {
  KnownClasses.insert(D->getNameAsString());
  NeededClassTypes.insert(D->getNameAsString());
  // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef >
  // @class Foo;  or  @mixin Foo;  ->  typedef struct { } OBJC_CLASS_Foo;
  std::string Name = D->getNameAsString();
  std::string Guard = "OBJC_CLASS_" + Name + "_DEFINED";
  std::string S = "#ifndef " + Guard + "\n"
                  "#define " + Guard + "\n"
                  "struct OBJC_CLASS_" + Name + ";\n"
                  "typedef struct OBJC_CLASS_" + Name + " OBJC_CLASS_" + Name + ";\n"
                  "#endif";
  SourceLocation End = Lexer::findLocationAfterToken(
      D->getEndLoc(), tok::semi, *SM, LangOpts, false);
  SourceLocation Begin = D->getBeginLoc();
  SourceRange R = End.isValid()
      ? SourceRange(Begin, End.getLocWithOffset(-1))
      : D->getSourceRange();
  ReplaceText(R, S);
  // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef <
}

// @mulle-objc@ emit-c: class names used as C types >
// C declarations are legal inside an @interface. They are represented as
// top-level declarations but their source range is inside the interface, which
// the interface emitter replaces wholesale. Carry them over into the emitted
// struct block so prototypes and forward declarations keep their order.
void RewriteMulleObjC::RewriteClassNameTokens(std::string &Text) {
  size_t Pos = 0;
  while (Pos < Text.size()) {
    if (!(std::isalpha((unsigned char) Text[Pos]) || Text[Pos] == '_')) {
      ++Pos;
      continue;
    }
    size_t Start = Pos++;
    while (Pos < Text.size() &&
           (std::isalnum((unsigned char) Text[Pos]) || Text[Pos] == '_'))
      ++Pos;
    std::string Name = Text.substr(Start, Pos - Start);
    if (!KnownClasses.count(Name))
      continue;
    size_t Look = Pos;
    while (Look < Text.size() &&
           (Text[Look] == ' ' || Text[Look] == '\t' || Text[Look] == '\n' ||
            Text[Look] == '\r'))
      ++Look;
    if (Look >= Text.size() || Text[Look] != '*')
      continue;
    Text.replace(Start, Name.size(), "OBJC_CLASS_" + Name);
    Pos = Start + 11 + Name.size();
  }
}

void RewriteMulleObjC::AppendInterfaceCExtras(ObjCInterfaceDecl *D,
                                              std::string &Out) {
  SourceRange IR(D->getAtStartLoc(), D->getAtEndRange().getEnd());
  if (!IR.isValid())
    return;

  std::vector<std::pair<unsigned, std::string>> Extras;
  for (Decl *Sub : Context->getTranslationUnitDecl()->decls()) {
    if (!Sub || Sub == D || Sub->isImplicit())
      continue;
    if (isa<ObjCInterfaceDecl>(Sub) || isa<ObjCImplementationDecl>(Sub) ||
        isa<ObjCCategoryDecl>(Sub) || isa<ObjCCategoryImplDecl>(Sub) ||
        isa<ObjCProtocolDecl>(Sub) || isa<ObjCMethodDecl>(Sub) ||
        isa<ObjCPropertyDecl>(Sub) || isa<ObjCIvarDecl>(Sub))
      continue;
    if (!(isa<FunctionDecl>(Sub) || isa<VarDecl>(Sub) ||
          isa<TypedefDecl>(Sub) || isa<TypeAliasDecl>(Sub) ||
          isa<RecordDecl>(Sub) || isa<EnumDecl>(Sub)))
      continue;
    if (auto *RD = dyn_cast<RecordDecl>(Sub))
      if (!RD->isThisDeclarationADefinition())
        continue;
    if (auto *ED = dyn_cast<EnumDecl>(Sub))
      if (!ED->isThisDeclarationADefinition())
        continue;

    SourceLocation Begin = SM->getExpansionLoc(Sub->getBeginLoc());
    SourceLocation End   = SM->getExpansionLoc(Sub->getEndLoc());
    if (!Begin.isValid() || !End.isValid() ||
        !SM->isWrittenInSameFile(Begin, IR.getBegin()) ||
        Begin < IR.getBegin() || End > IR.getEnd())
      continue;

    // Use the source spelling. The interface replacement below owns this
    // region, so source edits inside it would be discarded or fight with the
    // replacement. The class-token pass handles the C type spellings here.
    std::string Text;
    if (End.isValid() && SM->isWrittenInSameFile(Begin, End)) {
      const char *StartPtr = SM->getCharacterData(Begin);
      SourceLocation TokenEnd =
          Lexer::getLocForEndOfToken(End, 0, *SM, LangOpts);
      const char *EndPtr = TokenEnd.isValid()
                               ? SM->getCharacterData(TokenEnd)
                               : nullptr;
      if (!EndPtr)
        EndPtr = SM->getCharacterData(End) + 1;
      if (StartPtr && EndPtr && EndPtr >= StartPtr)
        Text.assign(StartPtr, EndPtr + 1);
    }
    if (Text.empty())
      continue;
    if ((isa<FunctionDecl>(Sub) || isa<VarDecl>(Sub) ||
         isa<TypedefDecl>(Sub) || isa<TypeAliasDecl>(Sub)) &&
        !Text.empty() && Text.back() != ';' && Text.back() != '}') {
      while (!Text.empty() && (Text.back() == ' ' || Text.back() == '\t' ||
                               Text.back() == '\n' || Text.back() == '\r'))
        Text.pop_back();
      Text += ';';
    }
    RewriteClassNameTokens(Text);
    Extras.push_back({SM->getFileOffset(Begin), Text});
  }

  std::sort(Extras.begin(), Extras.end(),
            [](const auto &A, const auto &B) { return A.first < B.first; });
  for (auto &E : Extras)
    Out += "\n" + E.second + "\n";
}
// @mulle-objc@ emit-c: class names used as C types <

// @mulle-objc@ emit-c: C declarations in ObjC containers >
// C functions may be defined between @implementation headers and methods and
// used by methods that appear before the definition. C has no whole-file
// resolution, so make the definitions visible up front.
void RewriteMulleObjC::EmitImplementationCPrototypes(Decl *D, SourceRange IR) {
  if (!IR.isValid())
    return;

  SourceLocation InsertAt;
  if (auto *ID = dyn_cast<ObjCImplementationDecl>(D))
    for (auto *M : ID->methods())
      if (M->hasBody()) { InsertAt = M->getBeginLoc(); break; }
  if (InsertAt.isInvalid())
    if (auto *CD = dyn_cast<ObjCCategoryImplDecl>(D))
      for (auto *M : CD->methods())
        if (M->hasBody()) { InsertAt = M->getBeginLoc(); break; }
  if (InsertAt.isInvalid())
    return;

  std::string Protos;
  for (Decl *Sub : Context->getTranslationUnitDecl()->decls()) {
    auto *FD = dyn_cast<FunctionDecl>(Sub);
    if (!FD || FD->isImplicit() || !FD->doesThisDeclarationHaveABody())
      continue;
    SourceLocation Begin = SM->getExpansionLoc(FD->getBeginLoc());
    SourceLocation End   = SM->getExpansionLoc(FD->getEndLoc());
    if (!Begin.isValid() || !End.isValid() ||
        !SM->isWrittenInSameFile(Begin, IR.getBegin()) ||
        Begin < IR.getBegin() || End > IR.getEnd())
      continue;

    // Only needed when a use appears before the definition. Emitting every
    // prototype up front can make later struct tags prototype-scoped.
    SourceLocation DefBegin = SM->getExpansionLoc(FD->getBeginLoc());
    if (!DefBegin.isValid() || !SM->isWrittenInSameFile(IR.getBegin(), DefBegin))
      continue;
    unsigned BeginOff = SM->getFileOffset(IR.getBegin());
    unsigned DefOff   = SM->getFileOffset(DefBegin);
    if (DefOff <= BeginOff)
      continue;
    StringRef Prefix(SM->getCharacterData(IR.getBegin()), DefOff - BeginOff);
    std::string FName = FD->getNameAsString();
    bool UsedBefore = false;
    size_t Search = 0;
    while ((Search = Prefix.find(FName, Search)) != StringRef::npos) {
      bool LeftOk = Search == 0 || !(std::isalnum((unsigned char)
                          Prefix[Search - 1]) || Prefix[Search - 1] == '_');
      size_t After = Search + FName.size();
      bool RightOk = After >= Prefix.size() ||
                     !(std::isalnum((unsigned char) Prefix[After]) ||
                       Prefix[After] == '_');
      if (LeftOk && RightOk) { UsedBefore = true; break; }
      Search = After;
    }
    if (!UsedBefore)
      continue;

    if (FD->getStorageClass() == SC_Static)
      Protos += "static ";
    if (FD->isInlineSpecified())
      Protos += "inline ";
    Protos += PrintType(FD->getReturnType()) + " " +
              FD->getNameAsString() + "(";
    if (FD->getNumParams() == 0 && !FD->isVariadic())
      Protos += "void";
    for (unsigned i = 0; i < FD->getNumParams(); ++i) {
      if (i)
        Protos += ", ";
      Protos += PrintType(FD->getParamDecl(i)->getType());
    }
    if (FD->isVariadic()) {
      if (FD->getNumParams())
        Protos += ", ";
      Protos += "...";
    }
    Protos += ");\n";
  }
  if (Protos.empty())
    return;
  Rewrite.InsertTextBefore(InsertAt, Protos + "\n");
}
// @mulle-objc@ emit-c: C declarations in ObjC containers <

// @mulle-objc@ dependency directive >
void RewriteMulleObjC::EmitDependencyStub(ObjCImplDecl *D,
                                          SourceLocation InsertAt) {
  if (!D || InsertAt.isInvalid())
    return;

  bool HasSynthesizedDependencies = false;
  for (auto *M : D->methods())
    if (M->isSynthesizedDependencies()) {
      HasSynthesizedDependencies = true;
      break;
    }
  if (!HasSynthesizedDependencies)
    return;

  // Emit static dependency array and C stub before the implementation.
  std::string ClassName = D->getClassInterface()->getNameAsString();
  std::string SelfTypeName = "OBJC_CLASS_" + ClassName;
  std::string ArrName = ClassName + "_dependencies";
  std::string FnName  = ClassName + "_cm_dependencies";
  std::string ObjCName = "+[" + ClassName + " dependencies]";

  std::string Buf;
  llvm::raw_string_ostream OS(Buf);
  OS << "static struct _mulle_objc_dependency " << ArrName
     << "[] __attribute__((used)) =\n{\n";
  for (auto *DD : D->dependency_impls()) {
    std::string cid = DD->getClassName()->getName().str();
    uint32_t classHash = MulleObjCUniqueIdHashForString(cid);
    OS << "   { (mulle_objc_classid_t) 0x";
    OS.write_hex(classHash);
    OS << "U, ";
    if (IdentifierInfo *CatII = DD->getCategoryName()) {
      uint32_t catHash = MulleObjCUniqueIdHashForString(
          CatII->getName().str());
      OS << "(mulle_objc_categoryid_t) 0x";
      OS.write_hex(catHash);
      OS << "U";
    } else {
      OS << "MULLE_OBJC_NO_CATEGORYID";
    }
    OS << " },\n";
  }
  OS << "   { MULLE_OBJC_NO_CLASSID, MULLE_OBJC_NO_CATEGORYID }\n};\n";
  OS << "static void *\n" << FnName
     << "(" << SelfTypeName << " *self, mulle_objc_methodid_t _cmd, void *_param)"
     << (LangOpts.ObjCNoAsmNames ? "" : " __asm__(\"\\\"" + ObjCName + "\\\"\")")
     << ";\n"
     << "static void *\n" << FnName
     << "(" << SelfTypeName << " *self, mulle_objc_methodid_t _cmd, void *_param)\n"
     << "{\n   return " << ArrName << ";\n}\n";
  Rewrite.InsertTextBefore(InsertAt, Buf);
}

void RewriteMulleObjC::EraseDependencyDirectives(ObjCImplDecl *D) {
  if (!D)
    return;

  unsigned ImplStartOff = SM->getFileOffset(D->getAtStartLoc());
  unsigned ImplEndOff   = SM->getFileOffset(D->getEndLoc());
  for (auto *DD : D->dependency_impls()) {
    SourceLocation AtLoc = DD->getAtLoc();
    if (AtLoc.isInvalid())
      continue;

    // A directive produced by a macro (e.g. MULLE_OBJC_DEPENDS_ON_LIBRARY)
    // points into the macro body. Erase the invocation instead, so the
    // directive does not survive as a macro call in the emitted C.
    SourceLocation Loc = DD->getLocation();
    SourceLocation ExpLoc = SM->getExpansionLoc(Loc);
    bool IsMacro = ExpLoc.isValid() && ExpLoc != Loc;
    SourceLocation EraseLoc = IsMacro ? ExpLoc : AtLoc;
    unsigned EraseOff = SM->getFileOffset(EraseLoc);
    // Skip TU-level copies (their location is outside this implementation).
    if (EraseOff < ImplStartOff || EraseOff > ImplEndOff)
      continue;

    // Scan raw buffer from the directive/invocation forward to find ';'.
    const char *Start = SM->getCharacterData(EraseLoc);
    const char *p = Start;
    while (*p && *p != ';' && *p != '\n' && *p != '\r')
      ++p;
    if (*p == ';')
      ++p;
    unsigned Len = (Start <= p) ? (unsigned)(p - Start) : 0;
    if (Len > 0)
      Rewrite.ReplaceText(EraseLoc, Len, "");
  }
}
// @mulle-objc@ dependency directive <

void RewriteMulleObjC::RewriteInterfaceDecl(ObjCInterfaceDecl *D) {
  std::string Name = D->getNameAsString();
  std::string Guard = "OBJC_CLASS_" + Name + "_IVARS";

  // Own ivars as flat token list for the macro value
  std::string OwnIvars;
  for (auto *IV : D->ivars()) {
    // @mulle-objc@ class interface: class property ivars are classpair storage >
    bool IsClassPropertyIvar = false;
    for (auto *PD : D->class_properties())
      if (PD->getPropertyIvarDecl() == IV) {
        IsClassPropertyIvar = true;
        break;
      }
    if (IsClassPropertyIvar)
      continue;
    // @mulle-objc@ class interface: class property ivars are classpair storage <
    QualType T = IV->getType();
    std::string ivarName = IV->getNameAsString();
    // For array types, emit "base_type name[N]" not "base_type[N] name"
    if (auto *AT = Context->getAsArrayType(T)) {
      std::string base = PrintType(AT->getElementType());
      std::string suffix;
      if (auto *CAT = dyn_cast<ConstantArrayType>(AT))
        suffix = "[" + std::to_string(CAT->getZExtSize()) + "]";
      else
        suffix = "[]";
      OwnIvars += base + " " + ivarName + suffix;
    } else {
      OwnIvars += PrintTypeDecl(T, ivarName);
    }
    if (IV->isBitField()) {
      unsigned width = IV->getBitWidthValue();
      OwnIvars += ":";
      OwnIvars += std::to_string(width);
    }
    OwnIvars += "; ";
  }

  // The macro value inlines the superclass macro (expands at use-time)
  // Only include super macro if super has ivars (not a mixin).
  std::string MacroVal;
  if (ObjCInterfaceDecl *Super = D->getSuperClass()) {
    // Check if super has any ivars anywhere in its hierarchy
    bool superHasIvars = false;
    for (ObjCInterfaceDecl *C = Super; C; C = C->getSuperClass())
      if (C->ivar_begin() != C->ivar_end()) { superHasIvars = true; break; }
    if (superHasIvars)
      MacroVal += "OBJC_CLASS_" + Super->getNameAsString() + "_IVARS ";
  }
  MacroVal += OwnIvars;

  std::string S;
  llvm::raw_string_ostream OS(S);
  // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef >
  std::string TypeGuard = "OBJC_CLASS_" + Name + "_DEFINED";
  OS << "#ifndef " << Guard << "\n"
     << "#define " << Guard << " " << MacroVal << "\n"
     << "#endif\n"
     << "#ifndef " << TypeGuard << "\n"
     << "#define " << TypeGuard << "\n"
     << "typedef struct OBJC_CLASS_" << Name << " OBJC_CLASS_" << Name << ";\n"
     << "#endif\n"
     << "struct OBJC_CLASS_" << Name << " { " << Guard << " };";
  // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef <

  SourceLocation EndLoc = Lexer::getLocForEndOfToken(
      D->getAtEndRange().getEnd(), 0, *SM, LangOpts);
  // @mulle-objc@ strip objc_root_class attribute >
  // __attribute__((objc_root_class)) before @interface has no meaning in C output
  SourceLocation StartLoc = D->getAtStartLoc();
  {
    const char *buf = SM->getCharacterData(StartLoc);
    const char *fileStart = SM->getCharacterData(SM->getLocForStartOfFile(SM->getFileID(StartLoc)));
    // skip back past spaces/tabs on the current line only
    const char *p = buf - 1;
    while (p >= fileStart && (*p == ' ' || *p == '\t')) --p;
    // skip one newline
    if (p >= fileStart && *p == '\n') { --p; if (p >= fileStart && *p == '\r') --p; }
    // check for __attribute__((objc_root_class))
    static const char kAttr[] = "__attribute__((objc_root_class))";
    const size_t kLen = sizeof(kAttr) - 1;
    if (p >= fileStart + (ptrdiff_t)(kLen - 1) &&
        strncmp(p - kLen + 1, kAttr, kLen) == 0) {
      const char *attrStart = p - kLen + 1;
      // skip back past leading whitespace/newline before the attribute
      while (attrStart > fileStart && (attrStart[-1] == ' ' || attrStart[-1] == '\t')) --attrStart;
      if (attrStart > fileStart && attrStart[-1] == '\n') {
        --attrStart;
        if (attrStart > fileStart && attrStart[-1] == '\r') --attrStart;
      }
      StartLoc = StartLoc.getLocWithOffset(attrStart - buf);
    }
  }
  // @mulle-objc@ strip objc_root_class attribute <
  KnownClasses.insert(Name);
  NeededClassTypes.insert(Name);
  AppendInterfaceCExtras(D, S);
  SourceRange R(StartLoc, EndLoc.getLocWithOffset(-1));
  ReplaceText(R, S);
  EmittedIvarStructs.insert(Name);
}

// @mulle-objc@ emit-c: erase @end >
static SourceLocation MulleObjCFindAtEnd(SourceManager &SM,
                                          SourceLocation Begin,
                                          SourceLocation End) {
  if (Begin.isInvalid() || End.isInvalid())
    return SourceLocation();
  const char *Start = SM.getCharacterData(Begin);
  const char *At    = SM.getCharacterData(End);
  while (At > Start && strncmp(At, "@end", 4) != 0)
    --At;
  if (strncmp(At, "@end", 4) != 0)
    return SourceLocation();
  return End.getLocWithOffset(At - SM.getCharacterData(End));
}
// @mulle-objc@ emit-c: erase @end <

void RewriteMulleObjC::RewriteImplementationDecl(ObjCImplementationDecl *D) {
  CurrentClass = D->getClassInterface();

  // If the @interface/@mixin definition had invalid sloc (e.g. @mixin),
  // emit a bare typedef before the methods so the type is known.
  if (CurrentClass && EmittedIvarStructs.find(CurrentClass->getNameAsString()) == EmittedIvarStructs.end()) {
    std::string Name = CurrentClass->getNameAsString();
    // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef >
    Rewrite.InsertTextBefore(D->getAtStartLoc(),
        "#ifndef OBJC_CLASS_" + Name + "_DEFINED\n"
        "#define OBJC_CLASS_" + Name + "_DEFINED\n"
        "typedef struct OBJC_CLASS_" + Name + " OBJC_CLASS_" + Name + ";\n"
        "#endif\n"
        "struct OBJC_CLASS_" + Name + " { };\n");
    // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef <
    EmittedIvarStructs.insert(Name);
  }

  // (class property storage is now in the classpair allocation — no __Self__ struct needed)

  for (auto *M : D->methods()) {
    if (M->isAlias()) {
      // Erase the @method_implementation line.
      const char *Start = SM->getCharacterData(M->getBeginLoc());
      const char *p = Start;
      while (p > SM->getCharacterData(SM->getLocForStartOfFile(SM->getFileID(M->getBeginLoc()))) && *p != '@')
        --p;
      const char *q = Start;
      while (*q && *q != ';') ++q;
      if (*q == ';') ++q;
      SourceLocation AtLoc = M->getBeginLoc().getLocWithOffset(p - Start);
      Rewrite.ReplaceText(AtLoc, q - p, "");
    } else if (M->isSynthesizedAccessorStub()) {
      // Implicit or explicit @synthesize — emit C accessor before @implementation
      const ObjCPropertyDecl *PD = M->findPropertyDecl();
      if (!PD) continue;
      // Skip class property synthesized stubs — handled separately (v21)
      if (PD->isClassProperty()) continue;
      ObjCIvarDecl *IVar = nullptr;
      // find the ivar from property_impls, or fall back to _propName convention
      for (auto *PI : D->property_impls())
        if (PI->getPropertyDecl() == PD) { IVar = PI->getPropertyIvarDecl(); break; }
      std::string IVarName = IVar ? IVar->getNameAsString()
                                  : "_" + PD->getNameAsString();
      std::string IVarType = PrintType(IVar ? IVar->getType() : PD->getType());
      std::string ClassName = D->getClassInterface()->getNameAsString();
      std::string CName = MethodCName(M, D->getClassInterface());
      std::string Fn;
      llvm::raw_string_ostream FOS(Fn);
      std::string ObjCName = (M->isInstanceMethod() ? "-[" : "+[")
          + D->getClassInterface()->getNameAsString() + " "
          + M->getSelector().getAsString() + "]";
      // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef >
      std::string SelfTypeName = "OBJC_CLASS_" + ClassName;
      FOS << "static void *\n" << CName
          << "(" << SelfTypeName << " *self, mulle_objc_methodid_t _cmd, void *_param)"
          << (LangOpts.ObjCNoAsmNames ? "" : " __asm__(\"\\\"" + ObjCName + "\\\"\")")
          << ";\n"
          << "static void *\n" << CName
          << "(" << SelfTypeName << " *self, mulle_objc_methodid_t _cmd, void *_param)\n{\n";
      // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef <
      if (M->getSelector().getNumArgs() == 0)
      {
        // @mulle-objc@ MetaABI: aggregate getter result >
        //
        // A getter whose result does not fit into the pointer result slot
        // (struct, union, float, double, ...) writes it through `_param` and
        // returns the slot, exactly like `return EXPR` in a method body.
        // Casting such a value to intptr_t is invalid for aggregates and
        // numerically wrong for floating point.
        //
        if (M->getRvalRecord())
          FOS << "  *(" << IVarType << " *) _param = self->" << IVarName
              << ";\n  return _param;\n}\n";
        else
          FOS << "  return (void *)(intptr_t) self->" << IVarName << ";\n}\n";
        // @mulle-objc@ MetaABI: aggregate getter result <
      }
      else
      {
        auto Attrs = PD->getPropertyAttributes();
        std::string ParamValue =
            M->isMetaABIVoidPointerParam()
                ? MulleObjCMetaABIPackedValueExpr(PD->getType(), IVarType,
                                                  "_param")
                : "*(" + IVarType + " *)_param";
        // @mulle-objc@ copy cstring property >
        //
        // a 'copy' char * is not an object, the runtime duplicates the
        // string with the allocator of the instance instead
        //
        if( Attrs & ObjCPropertyAttribute::kind_copy_cstring)
        {
          uint32_t Bits = 0x1 | (PD->isAtomic() ? 0x2 : 0x0) | 0x4;
          std::string BitsHex;
          llvm::raw_string_ostream BHS(BitsHex);
          BHS << "0x";
          BHS.write_hex(Bits);
          FOS << "  mulle_objc_object_set_property_cstring( self, _cmd,\n"
              << "                                          (ptrdiff_t) ((char *)"
              << " &self->" << IVarName << " - (char *) self),\n"
              << "                                          (char *) (" << ParamValue << "),\n"
              << "                                          " << BHS.str() << ");\n"
              << "  return NULL;\n}\n";
        }
        // @mulle-objc@ copy cstring property <
        // @mulle-objc@ synthesized retain/copy setter >
        //
        // Metadata advertises retain/copy semantics and the runtime clears
        // properties through their setter. Dispatch through the runtime helper
        // so retain/copy/release are not silently dropped in the C output.
        //
        else if( PD->isRetaining() &&
                 PD->getType()->hasObjCPointerRepresentation())
        {
          uint32_t Bits = (PD->isAtomic() ? 0x2 : 0x0)
                        | (PD->isAutorelease() ? 0x0 : 0x1)
                        | ((Attrs & ObjCPropertyAttribute::kind_copy) ? 0x4 : 0x0);
          std::string BitsHex;
          llvm::raw_string_ostream BHS(BitsHex);
          BHS << "0x";
          BHS.write_hex(Bits);
          FOS << "  mulle_objc_object_set_property_value( self, _cmd,\n"
              << "                                        (ptrdiff_t) ((char *)"
              << " &self->" << IVarName << " - (char *) self),\n"
              << "                                        (void *) (" << ParamValue << "),\n"
              << "                                        " << BHS.str() << ");\n"
              << "  return NULL;\n}\n";
        }
        // @mulle-objc@ synthesized retain/copy setter <
        else
          FOS << "  self->" << IVarName << " = " << ParamValue
              << ";\n  return NULL;\n}\n";
      }
      Rewrite.InsertTextBefore(D->getAtStartLoc(), Fn);
    // @mulle-objc@ dependency directive >
    } else if (M->isSynthesizedDependencies()) {
      EmitDependencyStub(D, D->getAtStartLoc());
    // @mulle-objc@ dependency directive <
    } else if (M->hasBody())
      RewriteMethodDecl(M, D);
  }

  // @mulle-objc@ dependency directive: erase impl-scope @dependency directives >
  EraseDependencyDirectives(D);
  // @mulle-objc@ dependency directive <

  // @synthesize: erase (accessor already emitted above); @dynamic: no-op comment
  for (auto *PI : D->property_impls()) {
    SourceLocation Beg = PI->getBeginLoc();
    if (Beg.isInvalid()) continue;  // implicit synthesize — no source to erase
    SourceLocation End = Lexer::findLocationAfterToken(
        PI->getSourceRange().getEnd(), tok::semi, *SM, LangOpts, false);
    if (End.isInvalid())
      End = PI->getSourceRange().getEnd();
    unsigned Len = SM->getFileOffset(End) - SM->getFileOffset(Beg);
    std::string Comment = (PI->getPropertyImplementation() == ObjCPropertyImplDecl::Synthesize)
        ? "/* @synthesize */" : "/* @dynamic */";
    Rewrite.ReplaceText(Beg, Len, Comment);
  }

  EmitImplementationCPrototypes(D, SourceRange(D->getAtStartLoc(),
                                               D->getEndLoc()));

  // Erase "@implementation ClassName" header line — find end of that line
  // D->getAtStartLoc() = '@', D->getLocation() = class name identifier
  // Advance past the class name to end of line
  SourceLocation ImplEnd = D->getLocation();
  // Move past the class name token
  ImplEnd = Lexer::getLocForEndOfToken(ImplEnd, 0, *SM, LangOpts);
  unsigned Len = SM->getFileOffset(ImplEnd) - SM->getFileOffset(D->getAtStartLoc());
  Rewrite.ReplaceText(D->getAtStartLoc(), Len, "");

  // @mulle-objc@ emit-c: erase @end >
  // Erase @end (4 chars)
  SourceLocation End = MulleObjCFindAtEnd(*SM, D->getAtStartLoc(), D->getEndLoc());
  if (End.isValid())
    Rewrite.ReplaceText(End, 4, "");
  // @mulle-objc@ emit-c: erase @end <
}

// ---------------------------------------------------------------------------
// Build a C identifier for a method: -[Foo bar:baz:] -> Foo_im_bar_baz_
// ---------------------------------------------------------------------------
// @mulle-objc@ method bits >
uint32_t RewriteMulleObjC::MethodBits(const ObjCMethodDecl *M) {
  uint32_t bits = 0;
  bits |= LangOpts.ObjCAllocsAutoreleasedObjects    ? 0x04 : 0x00;
  bits |= M->isVariadic()                           ? 0x08 : 0x00;
  bits |= M->hasAttr<ObjCDesignatedInitializerAttr>() ? 0x20 : 0x00;
  for (auto *A : M->attrs())
    if (auto *Ann = dyn_cast<AnnotateAttr>(A)) {
      if      (Ann->getAnnotation() == "objc_user_0") bits |= 0x000800;
      else if (Ann->getAnnotation() == "objc_user_1") bits |= 0x001000;
      else if (Ann->getAnnotation() == "objc_user_2") bits |= 0x002000;
      else if (Ann->getAnnotation() == "objc_user_3") bits |= 0x004000;
      else if (Ann->getAnnotation() == "objc_user_4") bits |= 0x008000;
    }
  int family = M->getMethodFamily();
  if (family == OMF_None) {
    Selector sel = M->getSelector();
    if (sel.isUnarySelector() && !M->getReturnType()->isVoidType()) {
      family = 32; // getter
    } else if (M->getReturnType()->isVoidType() && sel.getNumArgs() == 1) {
      StringRef first = sel.getIdentifierInfoForSlot(0)->getName();
      auto sw = [](StringRef n, StringRef w) {
        return n.size() >= w.size() &&
               (n.size() == w.size() || !isLowercase(n[w.size()])) &&
               n.starts_with(w);
      };
      if      (sw(first, "set")        || sw(first, "mulleSet"))        family = 33;
      else if (sw(first, "addTo")      || sw(first, "mulleAddTo"))      family = 34;
      else if (sw(first, "removeFrom") || sw(first, "mulleRemoveFrom")) family = 35;
    }
  }
  bits |= (uint32_t)family << 16;
  return bits;
}
// @mulle-objc@ method bits <

std::string RewriteMulleObjC::MethodCName(const ObjCMethodDecl *M,
                                           const ObjCContainerDecl *CD) {
  std::string S = CD->getNameAsString();
  S += M->isInstanceMethod() ? "_im_" : "_cm_";
  // Replace ':' with '_' in selector
  std::string sel = M->getSelector().getAsString();
  for (char &c : sel)
    if (c == ':') c = '_';
  S += sel;
  return S;
}

// ---------------------------------------------------------------------------
// ObjC type encoding for a QualType (used in ivar signatures/hashes)
// ---------------------------------------------------------------------------
std::string RewriteMulleObjC::ObjCEncodeType(QualType T) {
  std::string enc;
  Context->getObjCEncodingForType(T, enc);
  return enc;
}

// ---------------------------------------------------------------------------
// Print a QualType as C — map ObjC types to C equivalents
// ---------------------------------------------------------------------------
// @mulle-objc@ emit-c: nested ObjC types in function pointers >
static bool MulleObjCTypeNeedsRewrite(QualType T) {
  if (T.isNull())
    return false;
  if (T->isObjCObjectPointerType() || T->isObjCIdType() ||
      T->isObjCClassType() || T->isObjCSelType())
    return true;
  if (auto *PT = T->getAs<PointerType>())
    return MulleObjCTypeNeedsRewrite(PT->getPointeeType());
  if (auto *FPT = T->getAs<FunctionProtoType>()) {
    if (MulleObjCTypeNeedsRewrite(FPT->getReturnType()))
      return true;
    for (unsigned i = 0; i < FPT->getNumParams(); ++i)
      if (MulleObjCTypeNeedsRewrite(FPT->getParamType(i)))
        return true;
    return false;
  }
  if (auto *FNT = T->getAs<FunctionNoProtoType>())
    return MulleObjCTypeNeedsRewrite(FNT->getReturnType());
  return false;
}
// @mulle-objc@ emit-c: nested ObjC types in function pointers <

std::string RewriteMulleObjC::PrintType(QualType T) {
  // @mulle-objc@ use OBJC_CLASS_ prefix for ObjC class pointer types >
  // ObjC class pointer: Foo * -> OBJC_CLASS_Foo *
  if (T->isObjCObjectPointerType()) {
    if (T->isObjCIdType())
      return "void *";
    if (auto *OPT = T->getAs<ObjCObjectPointerType>()) {
      if (auto *ID = OPT->getInterfaceDecl()) {
        NeededClassTypes.insert(ID->getNameAsString());
        return "OBJC_CLASS_" + ID->getNameAsString() + " *";
      }
    }
    return "void *";
  }
  if (T->isObjCIdType())
    return "void *";
  if (T->isObjCClassType())
    return "void *";
  if (T->isObjCSelType())
    return "mulle_objc_methodid_t";
  // id * -> void ** (pointer to ObjC object pointer)
  if (auto *PT = T->getAs<PointerType>()) {
    QualType Pointee = PT->getPointeeType();
    if (Pointee->isObjCObjectPointerType() || Pointee->isObjCIdType())
      return "void **";
    // @mulle-objc@ emit-c: nested ObjC types in function pointers >
    if (Pointee->getAs<FunctionProtoType>() ||
        Pointee->getAs<FunctionNoProtoType>())
      return PrintTypeDecl(T, "");
    // @mulle-objc@ emit-c: nested ObjC types in function pointers <
  }
  // @mulle-objc@ emit-c: nested ObjC types in function pointers >
  if (T->getAs<FunctionProtoType>() || T->getAs<FunctionNoProtoType>())
    return PrintTypeDecl(T, "");
  // @mulle-objc@ emit-c: nested ObjC types in function pointers <
  // @mulle-objc@ use OBJC_CLASS_ prefix for ObjC class pointer types <
  // Anonymous struct/union with no typedef name — emit inline definition
  // @mulle-objc@ anonymous struct/union ivar support >
  if (auto *RT = T->getAs<RecordType>()) {
    RecordDecl *RD = RT->getDecl();
    // Only inline-expand if truly anonymous (no identifier AND no typedef name)
    if (!RD->getIdentifier() && !RD->getTypedefNameForAnonDecl()) {
      std::string S;
      llvm::raw_string_ostream OS(S);
      OS << (RD->isUnion() ? "union" : "struct") << " { ";
      for (auto *FD : RD->fields())
        OS << PrintTypeDecl(FD->getType(), FD->getNameAsString()) << "; ";
      OS << "}";
      return OS.str();
    }
  }
  // @mulle-objc@ anonymous struct/union ivar support <
  // Everything else: use clang's printer
  std::string S;
  llvm::raw_string_ostream OS(S);
  T.print(OS, Context->getPrintingPolicy());
  // Clang's size_t builtin can print as __size_t, which is not a spelling
  // available to the generated C file.
  if (S == "__size_t")
    return "size_t";
  if (S == "__ssize_t")
    return "ssize_t";
  return OS.str();
}

// @mulle-objc@ class interface: class ivar access >
uint64_t
RewriteMulleObjC::ClassIvarOffset(const ObjCInterfaceDecl *ClassInterface,
                                  const ObjCIvarDecl *Ivar) {
  std::vector<const ObjCInterfaceDecl *> Hierarchy;
  for (const ObjCInterfaceDecl *C = ClassInterface; C; C = C->getSuperClass())
    Hierarchy.push_back(C);
  std::reverse(Hierarchy.begin(), Hierarchy.end());

  uint64_t Offset = 0;
  for (const ObjCInterfaceDecl *C : Hierarchy) {
    for (const ObjCPropertyDecl *PD : C->properties()) {
      uint64_t Align =
         Context->getTypeAlignInChars(PD->getType()).getQuantity();
      if (Align == 0)
        Align = 1;
      Offset = (Offset + Align - 1) / Align * Align;
      if (PD->getPropertyIvarDecl() == Ivar)
        return Offset;
      Offset += Context->getTypeSizeInChars(PD->getType()).getQuantity();
    }
  }
  return 0;
}
// @mulle-objc@ class interface: class ivar access <
// @mulle-objc@ emit-c: function pointer declarators >
std::string RewriteMulleObjC::PrintTypeDecl(QualType T, const std::string &Name) {
  if (auto *PT = T->getAs<PointerType>()) {
    QualType Pointee = PT->getPointeeType();
    if (Pointee->getAs<FunctionProtoType>() ||
        Pointee->getAs<FunctionNoProtoType>())
      return PrintTypeDecl(Pointee, "(*" + Name + ")");
    return PrintTypeDecl(Pointee, "*" + Name);
  }
  if (auto *BPT = T->getAs<BlockPointerType>())
    return PrintTypeDecl(BPT->getPointeeType(), "(^" + Name + ")");
  if (auto *FPT = T->getAs<FunctionProtoType>()) {
    std::string S;
    llvm::raw_string_ostream OS(S);
    OS << PrintType(FPT->getReturnType()) << " " << Name << "(";
    if (FPT->getNumParams() == 0 && !FPT->isVariadic())
      OS << "void";
    for (unsigned i = 0; i < FPT->getNumParams(); ++i) {
      if (i)
        OS << ", ";
      OS << PrintTypeDecl(FPT->getParamType(i), "");
    }
    if (FPT->isVariadic()) {
      if (FPT->getNumParams())
        OS << ", ";
      OS << "...";
    }
    OS << ")";
    return OS.str();
  }
  if (auto *FNT = T->getAs<FunctionNoProtoType>())
    return PrintType(FNT->getReturnType()) + " " + Name + "()";
  std::string S = PrintType(T);
  if (!Name.empty()) {
    S += " ";
    S += Name;
  }
  return S;
}
// @mulle-objc@ emit-c: function pointer declarators <

// ---------------------------------------------------------------------------
// Rewrite a single method to a C function
// ---------------------------------------------------------------------------
void RewriteMulleObjC::RewriteMethodDecl(ObjCMethodDecl *M,
                                          const ObjCContainerDecl *CD) {
  if (!M->hasBody()) return;

  // The ObjC name: -[Foo bar:baz:] or -[Foo(Cat) bar:baz:]
  std::string ObjCName;
  ObjCName += M->isInstanceMethod() ? '-' : '+';
  ObjCName += '[';
  if (const auto *CatImpl = dyn_cast<ObjCCategoryImplDecl>(M->getDeclContext()))
  {
    ObjCName += CatImpl->getClassInterface()->getNameAsString();
    ObjCName += '(';
    ObjCName += CatImpl->getNameAsString();
    ObjCName += ')';
  }
  else
    ObjCName += CD->getNameAsString();
  ObjCName += ' ';
  ObjCName += M->getSelector().getAsString();
  ObjCName += ']';

  std::string CName = MethodCName(M, CD);

  // Build _param struct and unpack locals
  std::string ParamStructDef;
  std::string Unpack;
  RecordDecl *RD = M->getParamRecord();

  if (RD && (M->param_size() > 1 || M->isVariadic())) {
    // Multi-param or variadic: _param points to a struct
    // (mulle_vararg_start needs _param to be a typed struct pointer)
    std::string StructName = CName + "_t";
    llvm::raw_string_ostream SDef(ParamStructDef);
    SDef << "struct " << StructName << " { ";
    for (auto *FD : RD->fields())
      SDef << PrintTypeDecl(FD->getType(), FD->getNameAsString()) << "; ";
    SDef << "};\n";

    llvm::raw_string_ostream UOS(Unpack);
    // For variadic methods, keep _param as struct pointer (mulle_vararg_start uses it).
    // For non-variadic multi-param, unpack all fields.
    if (M->isVariadic()) {
      // _param is already typed struct pointer in the signature.
      for (auto *FD : RD->fields())
        UOS << "  " << PrintTypeDecl(FD->getType(), FD->getNameAsString())
            << " = _param->" << FD->getNameAsString() << ";\n";
    } else {
      // Multi-arg is always passed by pointer to struct (never tiny-packed).
      for (auto *FD : RD->fields())
        UOS << "  " << PrintTypeDecl(FD->getType(), FD->getNameAsString())
            << " = ((struct " << StructName << " *)_param)->"
            << FD->getNameAsString() << ";\n";
    }

  } else if (M->param_size() == 1) {
    // Single-param: a parameter that fits into a void * is packed by value in
    // the MetaABI slot. Larger parameters are passed by address.
    auto *P = *M->param_begin();
    llvm::raw_string_ostream UOS(Unpack);
    QualType PTy = P->getType();
    // @mulle-objc@ voidptr-packed single-param unpack >
    if (M->isMetaABIVoidPointerParam()) {
      if (PTy->isIntegralOrEnumerationType() ||
          PTy->isAnyPointerType() || PTy->isObjCObjectPointerType()) {
        UOS << "  " << PrintTypeDecl(PTy, P->getNameAsString()) << " = "
            << MulleObjCMetaABIPackedValueExpr(PTy, PrintType(PTy), "_param")
            << ";\n";
      } else {
        // Records/FP values are packed bit-for-bit into the slot.
        UOS << "  " << PrintTypeDecl(PTy, P->getNameAsString()) << ";\n";
        UOS << "  *(void **)&" << P->getNameAsString() << " = _param;\n";
      }
    } else {
      UOS << "  " << PrintTypeDecl(PTy, P->getNameAsString())
          << " = *(" << PrintTypeDecl(Context->getPointerType(PTy), "") << ")_param;\n";
    }
    // @mulle-objc@ voidptr-packed single-param unpack <
  }

  // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef >
  std::string SelfType = M->isInstanceMethod()
      ? "OBJC_CLASS_" + CD->getNameAsString() + " *"
      : "void *";
  // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef <
  std::string ParamType = (M->isVariadic() && RD)
      ? "struct " + CName + "_t *"
      : "void *";
  std::string WrapperRet =
      M->getReturnType()->isVoidType() ? "void " : "void *";
  // Build the C function signature with __asm__ for the ObjC name
  std::string Sig;
  llvm::raw_string_ostream SigOS(Sig);
  SigOS << "static " << WrapperRet << CName
        << "(" << SelfType << "self, mulle_objc_methodid_t _cmd, " << ParamType << "_param)"
        << (LangOpts.ObjCNoAsmNames ? "" : " __asm__(\"\\\"" + ObjCName + "\\\"\")")
        << ";\n"
        << "static " << WrapperRet << CName
        << "(" << SelfType << "self, mulle_objc_methodid_t _cmd, " << ParamType << "_param)\n";

  // Rewrite inner ObjC expressions in the body first
  InMethod = true;
  CurrentMethod = M;
  RewriteStmt(M->getBody());
  InMethod = false;
  CurrentMethod = nullptr;
  std::string BodyText = Rewrite.getRewrittenText(M->getBody()->getSourceRange());

  // Inject unpack locals after opening brace
  std::string FuncBody;
  if (!Unpack.empty() && !BodyText.empty() && BodyText[0] == '{')
    FuncBody = "{\n" + Unpack + BodyText.substr(1);
  else
    FuncBody = BodyText;
  std::string Full = ParamStructDef + Sig + FuncBody;

  SourceRange MRange(M->getBeginLoc(), M->getBody()->getEndLoc());
  Rewrite.ReplaceText(MRange.getBegin(), Rewrite.getRangeSize(MRange), Full);
}

void RewriteMulleObjC::RewriteCategoryDecl(ObjCCategoryDecl *D) {
  // @interface Foo (Cat) — just erase it, no C output needed
  ReplaceText(D->getSourceRange(), "");
}

void RewriteMulleObjC::RewriteCategoryImplDecl(ObjCCategoryImplDecl *D) {
  CurrentClass = D->getClassInterface();
  LoadCategories.push_back(D);
  HasObjCContent = true;

  for (auto *M : D->methods()) {
    if (M->isAlias()) {
      const char *Start = SM->getCharacterData(M->getBeginLoc());
      const char *p = Start;
      while (p > SM->getCharacterData(SM->getLocForStartOfFile(SM->getFileID(M->getBeginLoc()))) && *p != '@')
        --p;
      const char *q = Start;
      while (*q && *q != ';') ++q;
      if (*q == ';') ++q;
      Rewrite.ReplaceText(M->getBeginLoc().getLocWithOffset(p - Start), q - p, "");
    } else if (M->isSynthesizedDependencies()) {
      // Emitted by EmitDependencyStub below.
    } else if (M->hasBody())
      RewriteMethodDecl(M, D->getClassInterface());
  }

  SourceRange IR(D->getAtStartLoc(), D->getEndLoc());
  EmitImplementationCPrototypes(D, IR);

  // @mulle-objc@ dependency directive >
  EmitDependencyStub(D, D->getAtStartLoc());
  EraseDependencyDirectives(D);
  // @mulle-objc@ dependency directive <

  // Erase only the @implementation Foo (Cat) line, not C declarations before
  // the first method. Those declarations are valid C and must be preserved.
  const char *LinePtr = SM->getCharacterData(D->getAtStartLoc());
  const char *LineEnd = LinePtr;
  while (*LineEnd && *LineEnd != '\n')
    ++LineEnd;
  SourceLocation ImplEnd =
      D->getAtStartLoc().getLocWithOffset(LineEnd - LinePtr);
  unsigned Len =
      SM->getFileOffset(ImplEnd) - SM->getFileOffset(D->getAtStartLoc());
  Rewrite.ReplaceText(D->getAtStartLoc(), Len, "");

  // @mulle-objc@ emit-c: erase @end >
  // Erase @end
  SourceLocation End = MulleObjCFindAtEnd(*SM, D->getAtStartLoc(), D->getEndLoc());
  if (End.isValid())
    Rewrite.ReplaceText(End, 4, "");
  // @mulle-objc@ emit-c: erase @end <
}

void RewriteMulleObjC::RewriteProtocolDecl(ObjCProtocolDecl *D) {
  // @protocol — no C output needed, for definitions and forward declarations
  // alike. RewriteForwardClassDecl only handles @class.
  // @mulle-objc@ emit-c: erase forward @protocol declarations >
  SourceRange R      = D->getSourceRange();
  SourceLocation Begin = D->getBeginLoc();
  SourceLocation End   = R.getEnd();
  if (Begin.isInvalid())
    return;
  if (!D->isThisDeclarationADefinition()) {
    SourceLocation Semi = Lexer::findLocationAfterToken(
        End, tok::semi, *SM, LangOpts, false);
    if (Semi.isValid())
      End = Semi.getLocWithOffset(-1);
  }
  {
    // getBeginLoc() may point at the protocol name; extend back to the '@'.
    const char *Buf   = SM->getCharacterData(Begin);
    const char *Start = SM->getCharacterData(
        SM->getLocForStartOfFile(SM->getFileID(Begin)));
    const char *p     = Buf;
    while (p > Start && *p != '@')
      --p;
    if (*p == '@')
      Begin = Begin.getLocWithOffset(p - Buf);
  }
  ReplaceText(SourceRange(Begin, End), "");
  // @mulle-objc@ emit-c: erase forward @protocol declarations <
}

// ---------------------------------------------------------------------------
// ObjC expression implementations
// ---------------------------------------------------------------------------

void RewriteMulleObjC::RewriteSelectorExpr(ObjCSelectorExpr *E) {
  HasObjCContent = true;
  // @selector(foo:bar:)  ->  ((mulle_objc_methodid_t) 0x12345678UL)
  std::string selStr = E->getSelector().getAsString();
  uint32_t hash = MulleObjCUniqueIdHashForString(selStr);
  std::string S;
  llvm::raw_string_ostream OS(S);
  OS << "((mulle_objc_methodid_t) 0x";
  OS.write_hex(hash);
  OS << "UL) /* @selector(" << selStr << ") */";
  ReplaceText(E->getSourceRange(), OS.str(), true);
}

// @mulle-objc@ emit-c: @protocol() expression >
void RewriteMulleObjC::RewriteProtocolExpr(ObjCProtocolExpr *E) {
  // @protocol(foo) returns a mulle_objc_protocolid_t in mulle-objc.
  HasObjCContent = true;
  ObjCProtocolDecl *P = E->getProtocol();
  if (!P)
    return;
  std::string Name = P->getNameAsString();
  uint32_t hash = MulleObjCUniqueIdHashForString(Name);
  std::string S;
  llvm::raw_string_ostream OS(S);
  OS << "((mulle_objc_protocolid_t) 0x";
  OS.write_hex(hash);
  OS << "UL) /* @protocol(" << Name << ") */";
  ReplaceText(E->getSourceRange(), OS.str(), true);
}
// @mulle-objc@ emit-c: @protocol() expression <

// @mulle-objc@ use OBJC_CLASS_ prefix for class typedef >
void RewriteMulleObjC::RewriteTypeLoc(TypeLoc TL) {
  if (TL.isNull() || TL.getType().isNull() || !TL.getBeginLoc().isValid())
    return;
  if (auto ATL = TL.getAs<AttributedTypeLoc>()) {
    TypeLoc Modified = ATL.getModifiedLoc();
    if (!Modified.isNull()) {
      QualType MT = Modified.getType();
      if (MT->isObjCObjectPointerType() || MT->isObjCIdType() ||
          MT->isObjCClassType() || MT->isObjCSelType()) {
        // Ownership qualifiers are spelled before the ObjC type and have no C
        // equivalent. Drop them, then rewrite the modified type normally.
        if (ATL.isQualifier()) {
          SourceRange AR = ATL.getLocalSourceRange();
          if (AR.isValid())
            ReplaceText(AR, "");
        }
        RewriteTypeLoc(Modified);
        return;
      }
    }
  }

  if (auto FPTL = TL.getAs<FunctionProtoTypeLoc>()) {
    RewriteTypeLoc(FPTL.getReturnLoc());
    for (auto *P : FPTL.getParams())
      if (P->getTypeSourceInfo())
        RewriteTypeLoc(P->getTypeSourceInfo()->getTypeLoc());
    return;
  }

  QualType T = TL.getType();
  if (T->isObjCObjectPointerType() || T->isObjCIdType() ||
      T->isObjCClassType() || T->isObjCSelType()) {
    SourceRange R = TL.getSourceRange();
    if (R.isValid()) {
      auto Key = std::make_pair(R.getBegin().getRawEncoding(),
                                R.getEnd().getRawEncoding());
      if (!RewrittenTypeRanges.insert(Key).second)
        return;
      ReplaceText(R, PrintType(T));
    }
    return;
  }

  if (TypeLoc Next = TL.getNextTypeLoc())
    RewriteTypeLoc(Next);
}
// @mulle-objc@ use OBJC_CLASS_ prefix for class typedef <

// @mulle-objc@ emit-c: subclass-to-superclass pointer conversion >
// The emitted class structs are unrelated C structs, unlike ObjC object
// pointers. Make the legal upcast explicit where the source relied on it.
static const ObjCInterfaceDecl *MulleObjCInterfaceOf(QualType T) {
  if (auto *OPT = T->getAs<ObjCObjectPointerType>())
    return OPT->getInterfaceDecl();
  return nullptr;
}

static bool MulleObjCIsSubclassOf(const ObjCInterfaceDecl *Sub,
                                  const ObjCInterfaceDecl *Base) {
  for (const ObjCInterfaceDecl *C = Sub; C; C = C->getSuperClass())
    if (C->getCanonicalDecl() == Base->getCanonicalDecl())
      return true;
  return false;
}

bool RewriteMulleObjC::NeedsClassCast(QualType From, QualType To) const {
  const ObjCInterfaceDecl *FromI =
      MulleObjCInterfaceOf(From.getUnqualifiedType());
  const ObjCInterfaceDecl *ToI =
      MulleObjCInterfaceOf(To.getUnqualifiedType());
  if (!FromI || !ToI || FromI->getCanonicalDecl() == ToI->getCanonicalDecl())
    return false;
  return MulleObjCIsSubclassOf(FromI, ToI);
}

void RewriteMulleObjC::InsertClassCast(Expr *E, QualType To) {
  if (!E)
    return;
  // Clang records the ObjC-legal conversion as an ImplicitCastExpr whose type
  // is already the superclass. Look through it to find the C type that the
  // expression will actually have in the output.
  QualType From = E->IgnoreParenImpCasts()->getType();
  if (!NeedsClassCast(From, To))
    return;
  SourceLocation Loc = E->getBeginLoc();
  if (!Loc.isValid())
    return;
  // A macro argument is spelled at the invocation; a macro body is shared and
  // must not be edited at its definition.
  if (SM->isMacroArgExpansion(Loc))
    Loc = SM->getSpellingLoc(Loc);
  else if (SM->isMacroBodyExpansion(Loc))
    return;
  if (!Loc.isValid())
    return;
  Rewrite.InsertTextBefore(Loc, "(" + PrintType(To.getUnqualifiedType()) + ")");
}
// @mulle-objc@ emit-c: subclass-to-superclass pointer conversion <

void RewriteMulleObjC::RewriteDeclStmt(DeclStmt *S) {
  // @mulle-objc@ emit-c: multi-declarator id/Class >
  // `id p, q;` has one type token and two declarators. Replacing the type
  // with `void *` would leave `void * p, q;`, where q is a plain void. Add a
  // star to each declarator after the first so all of them stay pointers.
  unsigned VarCount = 0;
  bool MultiId = true;
  for (auto *D : S->decls()) {
    auto *VD = dyn_cast<VarDecl>(D);
    if (!VD)
      continue;
    ++VarCount;
    QualType T = VD->getType();
    if (!T->isObjCIdType() && !T->isObjCClassType())
      MultiId = false;
  }
  MultiId = MultiId && VarCount > 1;
  // @mulle-objc@ emit-c: multi-declarator id/Class <

  bool FirstVar = true;
  for (auto *D : S->decls()) {
    if (auto *VD = dyn_cast<VarDecl>(D)) {
      if (TypeSourceInfo *TSI = VD->getTypeSourceInfo())
        RewriteTypeLoc(TSI->getTypeLoc());
      if (Expr *Init = VD->getInit())
        InsertClassCast(Init, VD->getType());
      // @mulle-objc@ emit-c: multi-declarator id/Class >
      if (MultiId && !FirstVar && VD->getLocation().isValid())
        Rewrite.InsertTextBefore(VD->getLocation(), "*");
      FirstVar = false;
      // @mulle-objc@ emit-c: multi-declarator id/Class <
    }
    // Handle @defs(ClassName) inside a local struct declaration
    if (auto *RD = dyn_cast<RecordDecl>(D)) {
      for (auto *Field : RD->fields()) {
        if (!isa<ObjCAtDefsFieldDecl>(Field)) continue;
        SourceLocation LBrace = RD->getBraceRange().getBegin();
        if (LBrace.isInvalid()) break;
        const char *Buf = SM->getCharacterData(LBrace);
        const char *p = Buf;
        while (*p && strncmp(p, "@defs(", 6) != 0) ++p;
        if (strncmp(p, "@defs(", 6) != 0) break;
        const char *nameStart = p + 6;
        while (*nameStart == ' ') ++nameStart;
        const char *nameEnd = nameStart;
        while (*nameEnd && *nameEnd != ')' && *nameEnd != ' ') ++nameEnd;
        std::string ClassName(nameStart, nameEnd - nameStart);
        const char *end = nameEnd;
        while (*end && *end != ')') ++end;
        if (*end == ')') ++end;
        SourceLocation DefsLoc = LBrace.getLocWithOffset(p - Buf);
        Rewrite.ReplaceText(DefsLoc, end - p, "OBJC_CLASS_" + ClassName + "_IVARS");
        break;
      }
      continue;
    }
  }
}

void RewriteMulleObjC::RewriteThrowStmt(ObjCAtThrowStmt *S) {
  if (Expr *E = S->getThrowExpr()) {
    // The expression is already rewritten in-place (bottom-up).
    // Just replace "@throw " with "mulle_objc_exception_throw(" and
    // append ", 0)" before the semicolon.
    // @throw is 6 chars; replace up to (but not including) the expression.
    unsigned ThrowLen = SM->getFileOffset(E->getBeginLoc())
                      - SM->getFileOffset(S->getBeginLoc());
    Rewrite.ReplaceText(S->getBeginLoc(), ThrowLen,
                        "mulle_objc_exception_throw(");
    // Insert ", 0)" after the expression's (original) end
    SourceLocation ExprEnd = Lexer::getLocForEndOfToken(
        E->getEndLoc(), 0, *SM, LangOpts);
    Rewrite.InsertTextBefore(ExprEnd, ", 0)");
  } else {
    // bare @throw; -> rethrow the exception extracted by the enclosing
    // @catch block. Replace through the semicolon as the AST range of a
    // bare throw does not necessarily include it.
    const char *Start = SM->getCharacterData(S->getBeginLoc());
    const char *P = Start;
    while (*P && *P != ';') ++P;
    if (*P == ';') ++P;
    Rewrite.ReplaceText(S->getBeginLoc(), P - Start,
                        "mulle_objc_exception_throw(_e, 0);");
  }
}

void RewriteMulleObjC::RewriteForCollectionStmt(ObjCForCollectionStmt *S) {
  // for (Type var in collection) body
  // ->
  // { struct __objcFastEnumerationState _fe_state = {0};
  //   id _fe_buf[16];
  //   uintptr_t _fe_count, _fe_idx, _fe_mutations;
  //   Type var;
  //   _fe_count = (uintptr_t)(intptr_t)mulle_objc_object_call(collection, hash,
  //       &(struct{struct __objcFastEnumerationState *rover_; id *objects_; uintptr_t count_;}){&_fe_state, _fe_buf, 16});
  //   if (_fe_count) { _fe_mutations = *_fe_state.mutationsPtr; _fe_idx = 0;
  //     for (;;) {
  //       if (_fe_idx >= _fe_count) {
  //         _fe_count = ...; if (!_fe_count) break; _fe_idx = 0; }
  //       if (*_fe_state.mutationsPtr != _fe_mutations) mulle_objc_enumeration_mutation(collection);
  //       var = _fe_state.itemsPtr[_fe_idx++];
  //       body
  //     }
  //   }
  // }

  static unsigned FeCount = 0;
  std::string idx = std::to_string(FeCount++);
  std::string state   = "_fe_state"   + idx;
  std::string buf     = "_fe_buf"     + idx;
  std::string count   = "_fe_count"   + idx;
  std::string fidx    = "_fe_idx"     + idx;
  std::string muts    = "_fe_muts"    + idx;

  // selector hash for countByEnumeratingWithState:objects:count:
  uint32_t selHash = MulleObjCUniqueIdHashForString("countByEnumeratingWithState:objects:count:");
  std::string hashStr;
  llvm::raw_string_ostream HS(hashStr);
  HS << "(mulle_objc_methodid_t) 0x"; HS.write_hex(selHash); HS << "UL";

  // collection expression (already rewritten by bottom-up recursion)
  std::string collText = Rewrite.getRewrittenText(S->getCollection()->getSourceRange());

  // loop variable — may be a DeclStmt (new var) or an existing expr
  std::string varDecl, varName;
  if (auto *DS = dyn_cast<DeclStmt>(S->getElement())) {
    auto *VD = cast<VarDecl>(DS->getSingleDecl());
    varName = VD->getNameAsString();
    varDecl = PrintTypeDecl(VD->getType(), varName) + ";\n  ";
  } else {
    varName = Rewrite.getRewrittenText(S->getElement()->getSourceRange());
  }

  // body (already rewritten)
  std::string bodyText = Rewrite.getRewrittenText(S->getBody()->getSourceRange());
  // Ensure body ends with semicolon if it's a bare expression statement
  if (!bodyText.empty() && bodyText.back() != '}' && bodyText.back() != ';')
    bodyText += ";";

  // call helper macro — use temp var to avoid macro comma issues
  std::string feParam = "_fe_param" + idx;
  std::string callExpr =
    "({ struct { struct __objcFastEnumerationState *rover_; void **objects_; uintptr_t count_; } " + feParam +
    " = { &" + state + ", (void **)" + buf + ", 16 }; "
    "(uintptr_t)(intptr_t)mulle_objc_object_call_c(" + collText + ", " + hashStr +
    ", &" + feParam + "); })";

  std::string R;
  R += "{ struct __objcFastEnumerationState " + state + " = { 0 };\n";
  R += "  void *" + buf + "[16];\n";
  R += "  uintptr_t " + count + ", " + fidx + ", " + muts + ";\n";
  R += "  " + varDecl;
  R += "  " + count + " = " + callExpr + ";\n";
  R += "  if (" + count + ") { " + muts + " = *" + state + ".mutationsPtr; " + fidx + " = 0;\n";
  R += "    for (;;) {\n";
  R += "      if (" + fidx + " >= " + count + ") {\n";
  R += "        " + count + " = " + callExpr + "; if (!" + count + ") break; " + fidx + " = 0; }\n";
  R += "      if (*" + state + ".mutationsPtr != " + muts + ") mulle_objc_enumeration_mutation(" + collText + ");\n";
  R += "      " + varName + " = " + state + ".itemsPtr[" + fidx + "++];\n";
  R += "      " + bodyText + "\n";
  R += "    }\n  }\n}";

  ReplaceText(S->getSourceRange(), R);
}

// @mulle-objc@ emit-c: @synchronized and literal expressions >
void RewriteMulleObjC::RewriteSynchronizedStmt(ObjCAtSynchronizedStmt *S) {
  HasObjCContent = true;
  NeedsSynchronized = true;
  static unsigned SyncCount = 0;
  std::string idx = std::to_string(SyncCount++);
  std::string obj = "_sync_obj_" + idx;
  std::string exc = "_sync_exc_" + idx;
  std::string err = "_sync_err_" + idx;
  std::string Expr = Rewrite.getRewrittenText(
      MulleObjCSpellingRange(Rewrite, S->getSynchExpr()->getSourceRange()));
  std::string Body = Rewrite.getRewrittenText(S->getSynchBody()->getSourceRange());

  std::string R;
  R += "{ void *" + obj + " = (void *) (" + Expr + ");\n";
  R += "  mulle_objc_sync_enter(" + obj + ");\n";
  R += "  { struct { void *exception; void *previous; void *unused[2]; jmp_buf buf; } "
       + exc + ";\n";
  R += "    mulle_objc_exception_tryenter(&" + exc + ", 0);\n";
  R += "    if( ! _setjmp(" + exc + ".buf))\n";
  R += "    " + Body + "\n";
  R += "    else {\n";
  R += "      void *" + err + " = mulle_objc_exception_extract(&" + exc + ", 0);\n";
  R += "      mulle_objc_exception_tryexit(&" + exc + ", 0);\n";
  R += "      mulle_objc_sync_exit(" + obj + ");\n";
  R += "      mulle_objc_exception_throw(" + err + ", 0);\n";
  R += "    }\n";
  R += "    mulle_objc_exception_tryexit(&" + exc + ", 0);\n";
  R += "    mulle_objc_sync_exit(" + obj + ");\n";
  R += "  }\n";
  R += "}";
  ReplaceText(S->getSourceRange(), R);
}

std::string RewriteMulleObjC::EmitClassMessageCall(
    ObjCMethodDecl *M, QualType ResultTy,
    const std::vector<std::string> &ArgTexts,
    const std::vector<QualType> &ArgTypes,
    const std::string &Prelude) {
  if (!M || ArgTexts.size() != ArgTypes.size() || ArgTexts.empty())
    return "";
  ObjCInterfaceDecl *ID = M->getClassInterface();
  if (!ID)
    return "";

  uint32_t classId = MulleObjCUniqueIdHashForString(ID->getNameAsString());
  std::string classHex;
  llvm::raw_string_ostream CH(classHex);
  CH << "0x"; CH.write_hex(classId); CH << "U";

  uint32_t selId = MulleObjCUniqueIdHashForString(M->getSelector().getAsString());
  std::string selHex;
  llvm::raw_string_ostream SH(selHex);
  SH << "(mulle_objc_methodid_t) 0x"; SH.write_hex(selId); SH << "UL";

  static unsigned LitCount = 0;
  std::string tmp = "_lit_p" + std::to_string(LitCount++);

  std::string S;
  llvm::raw_string_ostream OS(S);
  OS << "({ ";
  if (!Prelude.empty())
    OS << Prelude;
  if (ArgTexts.size() == 1) {
    OS << PrintType(ArgTypes[0]) << " " << tmp << " = " << ArgTexts[0] << "; ";
    OS << "mulle_objc_object_call_c("
       << "mulle_objc_lookup_class_c(0, (mulle_objc_classid_t) " << classHex
       << "), " << selHex << ", &" << tmp << "); })";
  } else {
    OS << "struct { ";
    for (unsigned i = 0; i < ArgTypes.size(); ++i)
      OS << PrintTypeDecl(ArgTypes[i], "a" + std::to_string(i)) << "; ";
    OS << "} " << tmp << " = { ";
    for (unsigned i = 0; i < ArgTexts.size(); ++i) {
      if (i) OS << ", ";
      OS << ArgTexts[i];
    }
    OS << " }; ";
    OS << "mulle_objc_object_call_c("
       << "mulle_objc_lookup_class_c(0, (mulle_objc_classid_t) " << classHex
       << "), " << selHex << ", &" << tmp << "); })";
  }
  return OS.str();
}

void RewriteMulleObjC::RewriteBoxedExpr(ObjCBoxedExpr *E) {
  HasObjCContent = true;
  ObjCMethodDecl *M = E->getBoxingMethod();
  if (!M)
    return;
  std::string Arg = Rewrite.getRewrittenText(
      MulleObjCSpellingRange(Rewrite, E->getSubExpr()->getSourceRange()));
  std::vector<std::string> Texts;
  std::vector<QualType> Types;
  std::string Prelude;

  if (M->param_size() == 1) {
    Texts.push_back(Arg);
    Types.push_back(M->getParamDecl(0)->getType());
  } else if (M->param_size() == 2 &&
             E->getSubExpr()->getType()->isRecordType()) {
    static unsigned BoxCount = 0;
    std::string tmp = "_lit_box" + std::to_string(BoxCount++);
    std::string Enc;
    Context->getObjCEncodingForType(E->getSubExpr()->getType(), Enc);
    Prelude = PrintType(E->getSubExpr()->getType()) + " " + tmp + " = " + Arg + "; ";
    Texts.push_back("&" + tmp);
    Types.push_back(M->getParamDecl(0)->getType());
    Texts.push_back("\"" + MulleObjCEscapeCString(Enc) + "\"");
    Types.push_back(M->getParamDecl(1)->getType());
  } else {
    return;
  }

  std::string Call = EmitClassMessageCall(M, E->getType(), Texts, Types, Prelude);
  if (!Call.empty())
    ReplaceText(E->getSourceRange(), Call);
}

void RewriteMulleObjC::RewriteObjCArrayLiteral(ObjCArrayLiteral *E) {
  HasObjCContent = true;
  ObjCMethodDecl *M = E->getArrayWithObjectsMethod();
  if (!M || M->param_size() != 2)
    return;
  unsigned N = E->getNumElements();
  static unsigned LitCount = 0;
  std::string idx = std::to_string(LitCount++);
  std::string objs = "_lit_objs_" + idx;
  std::string Prelude = "void *" + objs + "[" + std::to_string(N ? N : 1) + "] = { ";
  for (unsigned i = 0; i < N; ++i) {
    if (i) Prelude += ", ";
    Prelude += Rewrite.getRewrittenText(
        MulleObjCSpellingRange(Rewrite, E->getElement(i)->getSourceRange()));
  }
  Prelude += " }; ";

  std::vector<std::string> Texts = {objs, std::to_string(N)};
  std::vector<QualType> Types = {M->getParamDecl(0)->getType(),
                                 M->getParamDecl(1)->getType()};
  std::string Call = EmitClassMessageCall(M, E->getType(), Texts, Types, Prelude);
  if (!Call.empty())
    ReplaceText(E->getSourceRange(), Call);
}

void RewriteMulleObjC::RewriteObjCDictionaryLiteral(ObjCDictionaryLiteral *E) {
  HasObjCContent = true;
  ObjCMethodDecl *M = E->getDictWithObjectsMethod();
  if (!M || M->param_size() != 3)
    return;
  unsigned N = E->getNumElements();
  static unsigned LitCount = 0;
  std::string idx = std::to_string(LitCount++);
  std::string vals = "_lit_vals_" + idx;
  std::string keys = "_lit_keys_" + idx;
  std::string ArraySize = std::to_string(N ? N : 1);
  std::string Prelude = "void *" + vals + "[" + ArraySize + "] = { ";
  for (unsigned i = 0; i < N; ++i) {
    if (i) Prelude += ", ";
    Prelude += Rewrite.getRewrittenText(MulleObjCSpellingRange(
        Rewrite, E->getKeyValueElement(i).Value->getSourceRange()));
  }
  Prelude += " }; void *" + keys + "[" + ArraySize + "] = { ";
  for (unsigned i = 0; i < N; ++i) {
    if (i) Prelude += ", ";
    Prelude += Rewrite.getRewrittenText(MulleObjCSpellingRange(
        Rewrite, E->getKeyValueElement(i).Key->getSourceRange()));
  }
  Prelude += " }; ";

  std::vector<std::string> Texts = {vals, keys, std::to_string(N)};
  std::vector<QualType> Types = {M->getParamDecl(0)->getType(),
                                 M->getParamDecl(1)->getType(),
                                 M->getParamDecl(2)->getType()};
  std::string Call = EmitClassMessageCall(M, E->getType(), Texts, Types, Prelude);
  if (!Call.empty())
    ReplaceText(E->getSourceRange(), Call);
}
// @mulle-objc@ emit-c: @synchronized and literal expressions <

// @mulle-objc@ autoreleasepool rewrite >
void RewriteMulleObjC::RewriteAutoreleasePoolStmt(ObjCAutoreleasePoolStmt *S)
{
   NeedsAutoreleasePool = true;
   std::string universeName = LangOpts.ObjCUniverseName;
   uint32_t    universeHash = universeName.empty() ? 0
                              : MulleObjCUniqueIdHashForString(universeName);
   uint32_t    releaseHash  = MulleObjCUniqueIdHashForString("release");

   std::string hashHex;
   llvm::raw_string_ostream HS(hashHex);
   HS << "0x"; HS.write_hex(universeHash); HS << "U";

   std::string relHex;
   llvm::raw_string_ostream RS(relHex);
   RS << "0x"; RS.write_hex(releaseHash); RS << "U";

   // Replace "@autoreleasepool" (16 chars) with pool push
   std::string Open = "{ void *_pool = _MulleAutoreleasePoolPush(" + hashHex + ");";
   Rewrite.ReplaceText(S->getAtLoc(), 16, Open);

   // Replace closing '}' of the compound body with pop + '}'
   CompoundStmt *Body = cast<CompoundStmt>(S->getSubStmt());
   std::string Close = "mulle_objc_object_call_c(_pool, (mulle_objc_methodid_t) "
                       + relHex + ", NULL); } }";
   Rewrite.ReplaceText(Body->getRBracLoc(), 1, Close);
}
// @mulle-objc@ autoreleasepool rewrite <

void RewriteMulleObjC::RewriteTryStmt(ObjCAtTryStmt *S) {
  std::string excVar = "_exc_" + std::to_string(TryCount++);

  // Build the full replacement as a string, then do targeted replacements.
  // Strategy: replace @try -> opening of our block, rewrite @catch clauses,
  // rewrite @finally, and wrap everything.

  ObjCAtFinallyStmt *Finally = S->getFinallyStmt();
  unsigned NumCatch = S->getNumCatchStmts();

  // --- Replace "@try" (4 chars) with setup + if ---
  std::string TryOpen;
  TryOpen  = "{ struct { void *exception; void *previous; void *unused[2]; jmp_buf buf; } " + excVar + ";\n";
  TryOpen += "  mulle_objc_exception_tryenter(&" + excVar + ", 0);\n";
  TryOpen += "  if (!_setjmp(" + excVar + ".buf))";
  // @try is 4 chars
  Rewrite.ReplaceText(S->getAtTryLoc(), 4, TryOpen);

  // After the try body's closing brace, insert tryexit + else
  Stmt *TryBody = S->getTryBody();
  SourceLocation TryEnd = TryBody->getEndLoc(); // points to '}'
  std::string AfterTry = " mulle_objc_exception_tryexit(&" + excVar + ", 0); }";
  // insert before the '}' — replace '}' with '} tryexit; }'
  Rewrite.ReplaceText(TryEnd, 1, AfterTry);

  if (NumCatch > 0) {
    // Insert "else { void *_e = extract; " before first @catch
    ObjCAtCatchStmt *FirstCatch = S->getCatchStmt(0);
    std::string ElseOpen;
    ElseOpen  = " else {\n";
    ElseOpen += "  void *_e = mulle_objc_exception_extract(&" + excVar + ", 0);\n";
    ElseOpen += "  void *_rethrow = _e;\n";
    Rewrite.InsertTextBefore(FirstCatch->getBeginLoc(), ElseOpen);

    for (unsigned i = 0; i < NumCatch; ++i) {
      ObjCAtCatchStmt *Catch = S->getCatchStmt(i);
      VarDecl *CatchVar = Catch->getCatchParamDecl();

      std::string CatchPrefix = i == 0 ? "if " : "else if ";

      if (!CatchVar) {
        // @catch (...) — catch all. Clearing _rethrow makes the trailing
        // rethrow a no-op when this clause handles the exception.
        Rewrite.ReplaceText(Catch->getBeginLoc(),
            SM->getFileOffset(Catch->getRParenLoc()) + 1
            - SM->getFileOffset(Catch->getBeginLoc()),
            CatchPrefix + "((_rethrow = 0, 1))");
      } else {
        QualType T = CatchVar->getType();
        std::string CatchClass;
        if (auto *PT = T->getAs<ObjCObjectPointerType>())
          if (auto *ID = PT->getObjectType()->getInterface())
            CatchClass = ID->getNameAsString();

        std::string CatchVarName = CatchVar->getNameAsString();
        uint32_t classId = CatchClass.empty() ? 0
            : MulleObjCUniqueIdHashForString(CatchClass);

        std::string Cond;
        if (CatchClass.empty() || CatchClass == "id")
          Cond = CatchPrefix + "((_rethrow = 0, 1))";
        else {
          std::string hex;
          llvm::raw_string_ostream HS(hex);
          HS << "0x"; HS.write_hex(classId); HS << "U";
          Cond = CatchPrefix + "(mulle_objc_exception_match(_e, 0, (mulle_objc_classid_t) " + hex + "))";
        }

        // Replace "@catch (Type *var)" with "if (match) { Type *var = _e;"
        unsigned CatchHdrLen = SM->getFileOffset(Catch->getRParenLoc()) + 1
            - SM->getFileOffset(Catch->getBeginLoc());
        std::string CatchType = PrintType(T);
        Rewrite.ReplaceText(Catch->getBeginLoc(), CatchHdrLen,
            Cond + " { _rethrow = 0; " + CatchType + " " + CatchVarName +
            " = (" + CatchType + ") _e;");

        // Close the extra '{' after the catch body
        SourceLocation BodyEnd = Catch->getCatchBody()->getEndLoc();
        Rewrite.ReplaceText(BodyEnd, 1, "} }");
      }
    }

    // Close the else block, with rethrow if needed
    ObjCAtCatchStmt *LastCatch = S->getCatchStmt(NumCatch - 1);
    SourceLocation AfterLastCatch = LastCatch->getCatchBody()->getEndLoc();
    // We already replaced that '}' above — insert after it
    std::string ElseClose = "\n  if (_rethrow) mulle_objc_exception_throw(_rethrow, 0);\n}";
    Rewrite.InsertTextAfter(AfterLastCatch, ElseClose);
  } else {
    // No catch — just else { extract; rethrow }
    std::string ElseRethrow;
    ElseRethrow  = " else {\n";
    ElseRethrow += "  void *_rethrow = mulle_objc_exception_extract(&" + excVar + ", 0);\n";
    ElseRethrow += "  mulle_objc_exception_throw(_rethrow, 0);\n}";
    if (Finally)
      Rewrite.InsertTextBefore(Finally->getBeginLoc(), ElseRethrow);
    // else appended after try body — handled by AfterTry above
  }

  // @finally — just strip the keyword
  if (Finally)
    Rewrite.ReplaceText(Finally->getBeginLoc(), 8, ""); // "@finally" = 8 chars

  // Close outer block after everything
  SourceLocation End = S->getEndLoc();
  Rewrite.InsertTextAfter(End, "\n}");
}

void RewriteMulleObjC::RewriteReturnStmt(ReturnStmt *S) {
  if (!InMethod) return;
  Expr *RV = S->getRetValue();
  if (!RV) return;
  QualType T = RV->getType();
  // @mulle-objc@ emit-c: subclass-to-superclass pointer conversion >
  if (T->isObjCObjectPointerType() && CurrentMethod) {
    InsertClassCast(RV, CurrentMethod->getReturnType());
    return;
  }
  // @mulle-objc@ emit-c: subclass-to-superclass pointer conversion <
  // void* and ObjC pointer returns are already compatible with void*
  if (T->isPointerType() || T->isObjCObjectPointerType() || T->isVoidType())
    return;

  // Struct (aggregate) return via MetaABI:
  // _param points to the union; write the struct into it and return _param.
  if (CurrentMethod && CurrentMethod->getRvalRecord()) {
    std::string RetType = PrintType(T);
    // Replace: return EXPR  →  *( RetType *)_param = EXPR; return _param
    // We insert before `return` and after the expression.
    SourceLocation RetLoc = S->getBeginLoc(); // points to 'return'
    SourceLocation Begin  = RV->getBeginLoc();
    SourceLocation End    = Lexer::getLocForEndOfToken(RV->getEndLoc(), 0, *SM, LangOpts);
    // Replace 'return ' with '*( RetType *)_param = '
    unsigned RetToExpr = SM->getFileOffset(Begin) - SM->getFileOffset(RetLoc);
    Rewrite.ReplaceText(RetLoc, RetToExpr, "*((" + RetType + " *)_param) = ");
    // After expression insert '; return _param'
    Rewrite.InsertTextBefore(End, "; return _param");
    return;
  }

  // Wrap scalar: return (void*)(intptr_t)(expr)
  // Use InsertText to avoid clobbering already-rewritten sub-expressions.
  SourceLocation Begin = RV->getBeginLoc();
  SourceLocation End = Lexer::getLocForEndOfToken(RV->getEndLoc(), 0, *SM, LangOpts);
  Rewrite.InsertTextBefore(Begin, "(void *)(intptr_t)(");
  Rewrite.InsertTextBefore(End, ")");
}

void RewriteMulleObjC::RewriteMessageExpr(ObjCMessageExpr *E) {
  HasObjCContent = true;
  std::string S;
  llvm::raw_string_ostream OS(S);

  ObjCMessageExpr::ReceiverKind Kind = E->getReceiverKind();
  bool isSuper = (Kind == ObjCMessageExpr::SuperInstance ||
                  Kind == ObjCMessageExpr::SuperClass);

  // Receiver text
  std::string Receiver;
  std::string SuperId;
  if (isSuper) {
    Receiver = "self";
    ObjCInterfaceDecl *Super = CurrentClass ? CurrentClass->getSuperClass() : nullptr;
    std::string SuperClassName = Super ? Super->getNameAsString() : "";
    std::string CallerClassName = CurrentClass ? CurrentClass->getNameAsString() : "";
    std::string SelName = E->getSelector().getAsString();
    // superid = hash("CallerClass;selectorName") — matches codegen GetSuperIdentifier
    std::string superKey = CallerClassName + ";" + SelName;
    uint32_t superHash  = MulleObjCUniqueIdHashForString(superKey);
    uint32_t classHash  = MulleObjCUniqueIdHashForString(CallerClassName);
    uint32_t methodHash = MulleObjCUniqueIdHashForString(SelName);
    llvm::raw_string_ostream SOS(SuperId);
    SOS << "(mulle_objc_superid_t) 0x"; SOS.write_hex(superHash); SOS << "UL";
    // Collect for OBJC_SUPER_LOADS (deduplicate by superKey)
    bool found = false;
    for (auto &SE : LoadSupers) if (SE.name == superKey) { found = true; break; }
    if (!found)
      LoadSupers.push_back({superHash, superKey, classHash, methodHash});
  } else if (Kind == ObjCMessageExpr::Instance) {
    Receiver = Rewrite.getRewrittenText(MulleObjCSpellingRange(
        Rewrite, E->getInstanceReceiver()->getSourceRange()));
  } else {
    // class message — look up the infraclass at runtime
    ObjCInterfaceDecl *ID = E->getClassReceiver()
        ->castAs<ObjCObjectType>()->getInterface();
    uint32_t classId = MulleObjCUniqueIdHashForString(ID->getNameAsString());
    std::string hex;
    llvm::raw_string_ostream HS(hex);
    HS << "0x"; HS.write_hex(classId); HS << "U";
    Receiver = "mulle_objc_lookup_class_c(0, (mulle_objc_classid_t) " + hex + ")";
  }

  // Selector hash
  std::string SelStr = E->getSelector().getAsString();
  uint32_t Hash = MulleObjCUniqueIdHashForString(SelStr);
  std::string HashStr;
  llvm::raw_string_ostream HOS(HashStr);
  HOS << "(mulle_objc_methodid_t) 0x"; HOS.write_hex(Hash); HOS << "UL";

  // Return cast: message returns void*, cast to actual return type if needed
  QualType RetTy = E->getType();

  // MetaABI aggregate return: build union with rval field, read _p.rval after call.
  bool isAggregateReturn = false;
  if (RetTy->isRecordType() && !RetTy->isUnionType()) {
    if (auto *MD = E->getMethodDecl())
      isAggregateReturn = (MD->getRvalRecord() != nullptr);
    else
      isAggregateReturn = Context->typeNeedsMetaABIAlloca(RetTy);
  }

  bool needCast = !isAggregateReturn &&
                  !RetTy->isVoidType() &&
                  !RetTy->isObjCObjectPointerType() &&
                  !RetTy->isPointerType();
  std::string CastOpen, CastClose;
  if (needCast) {
    CastOpen  = "(" + PrintType(RetTy) + ")(intptr_t)(";
    CastClose = ")";
  }

  unsigned NumArgs = E->getNumArgs();

  if (isAggregateReturn) {
    // @mulle-objc@ --mulle-objc-portable-call: aggregate return via mulle_metaabi_call >
    if (LangOpts.ObjCPortableCall && !isSuper) {
      static unsigned PortAggCount = 0;
      std::string rName = "_mulle_r" + std::to_string(PortAggCount++);
      std::string retType = PrintType(RetTy);
      OS << "({ " << retType << " " << rName << "; mulle_metaabi_call( &" << rName
         << ", " << Receiver << ", " << HashStr;
      for (unsigned i = 0; i < NumArgs; ++i)
        OS << ", " << MulleObjCRewrittenMessageArgument(Rewrite, E->getArg(i), *Context);
      OS << "); " << rName << "; })";
      ReplaceText(E->getSourceRange(), OS.str(), true);
      return;
    }
    // @mulle-objc@ --mulle-objc-portable-call: aggregate return via mulle_metaabi_call <
    // Build: ({ union { struct { args... } v; void *space; RetType rval; } _p = { .v = { args } };
    //          mulle_objc_object_call_c(recv, sel, &_p); _p.rval; })
    static unsigned AggCount = 0;
    std::string pName = "_mulle_agg" + std::to_string(AggCount++);
    std::string retType = PrintType(RetTy);

    OS << "({ union { struct { ";
    Selector Sel = E->getSelector();
    unsigned NumSlots = Sel.getNumArgs();
    for (unsigned i = 0; i < NumArgs; ++i) {
      std::string fname = (i < NumSlots)
          ? Sel.getNameForSlot(i).str() + "_"
          : "_v" + std::to_string(i - NumSlots);
      OS << PrintTypeDecl(E->getArg(i)->getType(), fname) << "; ";
    }
    if (NumArgs == 0) OS << "void *_dummy; ";
    OS << "} v; void *space; " << retType << " rval; } " << pName;
    if (NumArgs > 0) {
      OS << " = { .v = { ";
      for (unsigned i = 0; i < NumArgs; ++i) {
        if (i) OS << ", ";
        OS << MulleObjCRewrittenMessageArgument(Rewrite, E->getArg(i), *Context);
      }
      OS << " } }";
    }
    OS << "; ";
    if (isSuper)
      OS << "mulle_objc_object_call_super_c(" << Receiver << ", " << HashStr << ", &" << pName << ", " << SuperId << ")";
    else
      OS << "mulle_objc_object_call_c(" << Receiver << ", " << HashStr << ", &" << pName << ")";
    OS << "; " << pName << ".rval; })";
    ReplaceText(E->getSourceRange(), OS.str(), true);
    return;
  }

  // @mulle-objc@ --mulle-objc-portable-call >
  if (LangOpts.ObjCPortableCall && !isSuper) {
    // Emit: ({ <RetType> _rval; mulle_metaabi_call( &_rval, obj, sel, args...); _rval; })
    // For void: mulle_metaabi_call( mulle_metaabi_void, obj, sel, args...)
    // For ObjC/pointer returns: use void* to avoid macro type mismatch
    static unsigned PortCount = 0;
    std::string rName = "_mulle_r" + std::to_string(PortCount++);
    bool isVoid = RetTy->isVoidType();
    bool isPtr  = RetTy->isPointerType() || RetTy->isObjCObjectPointerType();
    // Use intptr_t for pointer returns — the macro assigns intptr_t to the rval
    // via mulle_metaabi_zero_fp/_Generic, so void* would cause -Wint-conversion
    std::string rType = isPtr ? "intptr_t" : PrintType(RetTy);

    OS << "({ ";
    if (!isVoid)
      OS << rType << " " << rName << "; ";
    OS << "mulle_metaabi_call( ";
    if (isVoid)
      OS << "mulle_metaabi_void, ";
    else
      OS << "&" << rName << ", ";
    OS << Receiver << ", " << HashStr;
    for (unsigned i = 0; i < NumArgs; ++i)
      OS << ", " << MulleObjCRewrittenMessageArgument(Rewrite, E->getArg(i), *Context);
    OS << "); ";
    if (!isVoid) {
      if (isPtr)
        OS << "(" << PrintType(RetTy) << ") ";
      OS << rName << "; ";
    }
    OS << "})";
    ReplaceText(E->getSourceRange(), OS.str(), true);
    return;
  }
  // @mulle-objc@ --mulle-objc-portable-call <

  auto buildCall = [&](const std::string &param) {
    if (isSuper)
      OS << CastOpen << "mulle_objc_object_call_super_c(" << Receiver << ", " << HashStr << ", " << param << ", " << SuperId << ")" << CastClose;
    else
      OS << CastOpen << "mulle_objc_object_call_c(" << Receiver << ", " << HashStr << ", " << param << ")" << CastClose;
  };

  // At partial inlining (level 3+), retain/release bypass the message send.
  // When forceLevel is known, emit direct calls; otherwise use __MULLE_OBJC_INLINE_METHOD_CALLS__.
  // @mulle-objc@ full 5-level inline support + forceLevel emits direct calls >
  if (!isSuper && NumArgs == 0) {
    unsigned forceLevel = LangOpts.ObjCInlineMethodCalls;
    std::string selName = E->getSelector().getAsString();
    if (selName == "retain" || selName == "release") {
      bool isRetain = (selName == "retain");
      std::string inlineFn = isRetain ? "mulle_objc_object_retain_inline"
                                      : "mulle_objc_object_release_inline";
      std::string fallback = CastOpen
          + "mulle_objc_object_call_c(" + Receiver + ", " + HashStr + ", NULL)"
          + CastClose;

      if (forceLevel >= 3) {
        // known at rewrite time: use inline directly
        if (isRetain)
          OS << CastOpen << inlineFn << "(" << Receiver << ")" << CastClose;
        else
          OS << inlineFn << "(" << Receiver << ")";
      } else if (forceLevel != 0) {
        // known at rewrite time: no inline
        OS << fallback;
      } else {
        // Defer to the downstream compiler. Preprocessor directives must start
        // at column 0, so begin with a newline and leave the source ';' alone.
        OS << "\n#if __MULLE_OBJC_INLINE_METHOD_CALLS__ >= 3\n";
        if (isRetain)
          OS << CastOpen << inlineFn << "(" << Receiver << ")" << CastClose;
        else
          OS << inlineFn << "(" << Receiver << ")";
        OS << "\n#else\n" << fallback << "\n#endif\n";
        ReplaceText(E->getSourceRange(), OS.str(), true);
        return;
      }
    }
  }
  // @mulle-objc@ full 5-level inline support + forceLevel emits direct calls <

  if (NumArgs == 0) {
    buildCall("NULL");
  } else if (NumArgs == 1) {
    QualType ArgTy = E->getArg(0)->getType();
    std::string ArgText = MulleObjCRewrittenMessageArgument(Rewrite, E->getArg(0), *Context);
    bool isPacked = false;
    if (auto *MD = E->getMethodDecl())
      isPacked = MD->isMetaABIVoidPointerParam();
    if (ArgTy->isRecordType()) {
      // Struct/union: use a named temp to avoid compound-literal field-init confusion
      static unsigned TmpCount = 0;
      std::string tmpName = "_mulle_p" + std::to_string(TmpCount++);
      OS << "({ " << PrintType(ArgTy) << " " << tmpName << " = " << ArgText << "; ";
      // @mulle-objc@ voidptr-packed single-arg call >
      // A voidptr-compatible single parameter is packed by value into the
      // MetaABI slot. Use a void** pun to pack the struct bits.
      buildCall(isPacked ? "*(void **)&" + tmpName : "&" + tmpName);
      // @mulle-objc@ voidptr-packed single-arg call <
      OS << "; })";
    } else if (isPacked) {
      if (ArgTy->isIntegralOrEnumerationType()) {
        buildCall("(void *)(intptr_t)(" + ArgText + ")");
      } else if (ArgTy->isAnyPointerType() || ArgTy->isObjCObjectPointerType()) {
        buildCall("(void *)(" + ArgText + ")");
      } else {
        // Floating point/vector: pack the object representation into the slot.
        static unsigned TmpCount = 0;
        std::string tmpName = "_mulle_p" + std::to_string(TmpCount++);
        OS << "({ " << PrintType(ArgTy) << " " << tmpName << " = " << ArgText << "; ";
        buildCall("*(void **)&" + tmpName);
        OS << "; })";
      }
    } else {
      buildCall("&(" + PrintType(ArgTy) + "){ " + ArgText + " }");
    }
  } else {
    // Use a named temp variable to avoid macro argument comma confusion.
    static unsigned TmpCount = 0;
    std::string tmpName = "_mulle_p" + std::to_string(TmpCount++);
    std::string structType;
    llvm::raw_string_ostream TS(structType);
    TS << "struct { ";
    Selector Sel = E->getSelector();
    unsigned NumSlots = Sel.getNumArgs();
    for (unsigned i = 0; i < NumArgs; ++i) {
      std::string fname = (i < NumSlots)
          ? Sel.getNameForSlot(i).str() + "_"
          : "_v" + std::to_string(i - NumSlots);
      TS << PrintTypeDecl(E->getArg(i)->getType(), fname) << "; ";
    }
    TS << "}";
    OS << "({ " << structType << " " << tmpName << " = { ";
    for (unsigned i = 0; i < NumArgs; ++i) {
      if (i) OS << ", ";
      OS << MulleObjCRewrittenMessageArgument(Rewrite, E->getArg(i), *Context);
    }
    OS << " }; ";
    // Multi-arg is always passed by pointer to the combined struct (never tiny-packed).
    buildCall("&" + tmpName);
    OS << "; })";
  }

  ReplaceText(E->getSourceRange(), OS.str(), true);
}

void RewriteMulleObjC::RewriteStringLiteral(ObjCStringLiteral *E) {
  StringRef Str = E->getString()->getString();
  size_t Len = Str.size();
  char *S = const_cast<char *>(Str.data());

  std::string Out;
  llvm::raw_string_ostream OS(Out);

  uint64_t value = 0;
  if (MulleObjCChar7StringIs64Bit(S, Len)) {
    value = MulleObjCChar7StringEncode64(S, Len);
    value = (value << 3) | 0x4;
  } else if (MulleObjCChar5StringIs64Bit(S, Len)) {
    value = MulleObjCChar5StringEncode64(S, Len);
    value = (value << 3) | 0x1;
  }

  if (value) {
    OS << "((void *) 0x";
    OS.write_hex(value);
    OS << "ULL) /* @\"" << Str << "\" */";
  } else {
    // Static NSConstantString struct — isa-tag set at emit time; runtime patches
    // the tag with the real class pointer at load time.
    // Field layout (non-TAO): { intptr_t _rc; void *_isa; <data-ptr> *_s; unsigned _len; }
    // The object pointer is &_s (field 2), matching the compiler's alias.
    //
    // Classify into ASCII (tag 0) / UCS-2 (tag 1) / UCS-4 (tag 2), mirroring
    // ClassifyNSStringTier + CreateNSConstantStringStruct in CGObjCMulleRuntime.cpp.

    // Step 1: detect tier.
    int tier = 0; // ASCII
    bool hasHighBit = false;
    for (unsigned char c : Str)
      if (c & 0x80) { hasHighBit = true; break; }

    if (hasHighBit) {
      const llvm::UTF8 *Src    = (const llvm::UTF8 *) Str.data();
      const llvm::UTF8 *SrcEnd = Src + Str.size();
      bool isUCS2 = true;
      while (Src < SrcEnd) {
        llvm::UTF32 cp = 0;
        llvm::UTF32 *cpPtr = &cp;
        llvm::ConvertUTF8toUTF32(&Src, SrcEnd, &cpPtr, cpPtr + 1,
                                 llvm::lenientConversion);
        if (cp > 0x7FFF) { isUCS2 = false; break; }
      }
      tier = isUCS2 ? 1 : 2;
    }

    std::string VarName = "__nsstr_" + std::to_string(NSStringCount++);
    std::string Def;
    llvm::raw_string_ostream DS(Def);

    if (tier == 0) {
      // ASCII: inline string literal, char pointer, byte-length.
      DS << "static struct {\n"
         << "   intptr_t    _rc;\n"
         << "   void       *_isa;\n"
         << "   const char *_s;\n"
         << "   unsigned    _len;\n"
         << "} " << VarName << " = { (intptr_t) 0x";
      DS.write_hex((uint64_t)(INTPTR_MAX - 1));
      DS << ", (void *) 0, \"";
      for (char c : Str) { if (c == '"' || c == '\\') DS << '\\'; DS << c; }
      DS << "\", " << Len << " };\n";
      NSStringPtrs.push_back("(struct _mulle_objc_object *) &" + VarName + "._s");
      NSStringDefs += Def;
      OS << "((void *) &" << VarName << "._s) /* @\"" << Str << "\" */";

    } else if (tier == 1) {
      // UCS-2: transcode UTF-8 → int16_t[], codepoint count.
      std::string CharsName = VarName + "_chars";
      std::vector<uint16_t> Buf;
      const llvm::UTF8 *Src    = (const llvm::UTF8 *) Str.data();
      const llvm::UTF8 *SrcEnd = Src + Str.size();
      while (Src < SrcEnd) {
        llvm::UTF32 cp = 0;
        llvm::UTF32 *cpPtr = &cp;
        llvm::ConvertUTF8toUTF32(&Src, SrcEnd, &cpPtr, cpPtr + 1,
                                 llvm::lenientConversion);
        Buf.push_back((uint16_t) cp);
      }
      Buf.push_back(0);
      unsigned CodepointCount = (unsigned) Buf.size() - 1;
      DS << "static int16_t " << CharsName << "[] = {";
      for (uint16_t v : Buf) { DS << " 0x"; DS.write_hex((uint64_t) v); DS << ","; }
      DS << " };\n";
      DS << "static struct {\n"
         << "   intptr_t   _rc;\n"
         << "   void      *_isa;\n"
         << "   int16_t   *_s;\n"
         << "   unsigned   _len;\n"
         << "} " << VarName << " = { (intptr_t) 0x";
      DS.write_hex((uint64_t)(INTPTR_MAX - 1));
      DS << ", (void *) 1, " << CharsName << ", " << CodepointCount << " };\n";
      NSStringPtrs.push_back("(struct _mulle_objc_object *) &" + VarName + "._s");
      NSStringDefs += Def;
      OS << "((void *) &" << VarName << "._s) /* @\"" << Str << "\" */";

    } else {
      // UCS-4: transcode UTF-8 → uint32_t[], codepoint count.
      std::string CharsName = VarName + "_chars";
      std::vector<uint32_t> Buf;
      const llvm::UTF8 *Src    = (const llvm::UTF8 *) Str.data();
      const llvm::UTF8 *SrcEnd = Src + Str.size();
      while (Src < SrcEnd) {
        llvm::UTF32 cp = 0;
        llvm::UTF32 *cpPtr = &cp;
        llvm::ConvertUTF8toUTF32(&Src, SrcEnd, &cpPtr, cpPtr + 1,
                                 llvm::lenientConversion);
        Buf.push_back((uint32_t) cp);
      }
      Buf.push_back(0);
      unsigned CodepointCount = (unsigned) Buf.size() - 1;
      DS << "static uint32_t " << CharsName << "[] = {";
      for (uint32_t v : Buf) { DS << " 0x"; DS.write_hex((uint64_t) v); DS << ","; }
      DS << " };\n";
      DS << "static struct {\n"
         << "   intptr_t   _rc;\n"
         << "   void      *_isa;\n"
         << "   uint32_t  *_s;\n"
         << "   unsigned   _len;\n"
         << "} " << VarName << " = { (intptr_t) 0x";
      DS.write_hex((uint64_t)(INTPTR_MAX - 1));
      DS << ", (void *) 2, " << CharsName << ", " << CodepointCount << " };\n";
      NSStringPtrs.push_back("(struct _mulle_objc_object *) &" + VarName + "._s");
      NSStringDefs += Def;
      OS << "((void *) &" << VarName << "._s) /* @\"" << Str << "\" */";
    }
  }

  ReplaceText(E->getSourceRange(), OS.str(), true);
}

// @mulle-objc@ @signature >
void RewriteMulleObjC::RewriteSignatureExpr(ObjCSignatureExpr *E) {
  StringRef Encoding = E->getTypeEncoding();
  uint32_t  Bits     = E->getBits();
  uint16_t  Count    = E->getCount();

  std::string Out;
  llvm::raw_string_ostream OS(Out);

  std::string VarName = "__nssig_" + std::to_string(NSStringCount++);
  std::string Def;
  llvm::raw_string_ostream DS(Def);

  // Emit the encoding string as a separate static so VarName._types points to it.
  std::string TypesName = VarName + "_types";
  DS << "static const char " << TypesName << "[] = \"";
  for (char c : Encoding) { if (c == '"' || c == '\\') DS << '\\'; DS << c; }
  DS << "\";\n";

  // Emit the _NSConstantMethodSignature struct with TAO-conditional layout.
  // Without TAO: { intptr_t _rc; void *_isa; uint32_t _bits; uint16_t _count; uint16_t _extra; const char *_types; void *_infos; }
  // With TAO: two extra void* prepended.
  DS << "#ifdef __MULLE_OBJC_TAO__\n"
     << "static struct { void *_tao0; void *_tao1; intptr_t _rc; void *_isa;"
     << " unsigned int _bits; unsigned short _count; unsigned short _extra;"
     << " const char *_types; void *_infos; } " << VarName << " = {\n"
     << "   (void *) 0, (void *) 0,\n";
  DS << "   (intptr_t) 0x";
  DS.write_hex((uint64_t)(INTPTR_MAX - 1));
  DS << ", (void *) 4,\n"
     << "   " << Bits << "u, " << Count << "u, 0u,\n"
     << "   " << TypesName << ", (void *) 0\n"
     << "};\n"
     << "#else\n"
     << "static struct { intptr_t _rc; void *_isa;"
     << " unsigned int _bits; unsigned short _count; unsigned short _extra;"
     << " const char *_types; void *_infos; } " << VarName << " = {\n";
  DS << "   (intptr_t) 0x";
  DS.write_hex((uint64_t)(INTPTR_MAX - 1));
  DS << ", (void *) 4,\n"
     << "   " << Bits << "u, " << Count << "u, 0u,\n"
     << "   " << TypesName << ", (void *) 0\n"
     << "};\n"
     << "#endif\n";

  NSStringPtrs.push_back("(struct _mulle_objc_object *) &" + VarName + "._bits");
  NSStringDefs += Def;
  OS << "((void *) &" << VarName << "._bits) /* @signature(" << Encoding << ") */";

  ReplaceText(E->getSourceRange(), OS.str(), true);
}
// @mulle-objc@ @signature <

// @mulle-objc@ @invocation >
void RewriteMulleObjC::RewriteInvocationExpr(ObjCInvocationExpr *E) {
  std::string Out;
  llvm::raw_string_ostream OS(Out);

  auto SubText = [&](Expr *Sub) -> std::string {
    return Rewrite.getRewrittenText(
        MulleObjCSpellingRange(Rewrite, Sub->getSourceRange()));
  };

  if (E->isExplicit()) {
    // explicit form: sig is a compile-time @signature (already rewritten to
    // ((void*)&__nssig_N._bits)), sel may be compile-time or runtime.
    // Use NSInvocationCreateWithMetaABIFrame — same as prototype form.
    // frame: null (caller sets args via -setArgument:atIndex: if needed).
    OS << "NSInvocationCreateWithMetaABIFrame(";
    OS << SubText(E->getSigExpr()) << ", ";
    OS << SubText(E->getTarget()) << ", ";
    OS << SubText(E->getSelExpr()) << ", ";
    OS << "(void *) 0";  // frame — args not demoted in rewriter output
    for (unsigned i = 0, n = E->getNumArgs(); i < n; ++i)
      OS << " /* arg" << i << ": " << SubText(E->getArg(i)) << " */";
    OS << ", (void *) 0";  // imp
    OS << ")";
  } else {
    // prototype form (or nil-sig upgrade): we have the method decl and encoding.
    // Emit a static signature constant and call NSInvocationCreateWithMetaABIFrame.
    std::string VarName = "__nssig_" + std::to_string(NSStringCount++);
    std::string TypesName = VarName + "_types";
    StringRef Encoding = E->getTypeEncoding();
    uint32_t  Bits     = E->getBits();
    uint16_t  Count    = E->getCount();

    std::string Def;
    llvm::raw_string_ostream DS(Def);
    DS << "static const char " << TypesName << "[] = \"";
    for (char c : Encoding) { if (c == '"' || c == '\\') DS << '\\'; DS << c; }
    DS << "\";\n";
    DS << "#ifdef __MULLE_OBJC_TAO__\n"
       << "static struct { void *_tao0; void *_tao1; intptr_t _rc; void *_isa;"
       << " unsigned int _bits; unsigned short _count; unsigned short _extra;"
       << " const char *_types; void *_infos; } " << VarName << " = {\n"
       << "   (void *) 0, (void *) 0,\n"
       << "   (intptr_t) 0x7ffffffffffffffe, (void *) 4,\n"
       << "   " << Bits << "u, " << Count << "u, 0u,\n"
       << "   " << TypesName << ", (void *) 0\n"
       << "};\n#else\n"
       << "static struct { intptr_t _rc; void *_isa;"
       << " unsigned int _bits; unsigned short _count; unsigned short _extra;"
       << " const char *_types; void *_infos; } " << VarName << " = {\n"
       << "   (intptr_t) 0x7ffffffffffffffe, (void *) 4,\n"
       << "   " << Bits << "u, " << Count << "u, 0u,\n"
       << "   " << TypesName << ", (void *) 0\n"
       << "};\n#endif\n";
    NSStringPtrs.push_back("(struct _mulle_objc_object *) &" + VarName + "._bits");
    NSStringDefs += Def;

    uint32_t selHash = MulleObjCUniqueIdHashForString(E->getSelector().getAsString());
    OS << "NSInvocationCreateWithMetaABIFrame(";
    OS << "((void *) &" << VarName << "._bits), ";
    OS << SubText(E->getTarget()) << ", ";
    OS << "(mulle_objc_methodid_t) 0x";
    OS.write_hex(selHash);
    OS << "UL /* @selector(" << E->getSelector().getAsString() << ") */";
    // frame: first arg as void* for VoidPointer pType, else null
    unsigned pType = (Bits >> 24) & 0x3;
    if (pType == 0 && E->getNumArgs() >= 1)
      OS << ", (void *) " << SubText(E->getArg(0));
    else
      OS << ", (void *) 0";
    // imp: emit actual IMP if = IMP suffix, else null
    if (E->getImpExpr())
      OS << ", (void *) " << SubText(E->getImpExpr());
    else
      OS << ", (void *) 0";
    OS << ")";
  }

  // @mulle-objc@ @invocation = IMP — imp already passed as 5th arg above.

  ReplaceText(E->getSourceRange(), Out);
}
// @mulle-objc@ @invocation <

} // anonymous namespace

// @mulle-objc@ emit-c selective macro expansion entry >
bool clang::RewriteMulleObjCAction::BeginSourceFileAction(
    CompilerInstance &CI) {
  const FrontendInputFile &Input = getCurrentInput();
  if (!Input.isFile() || Input.getKind().getFormat() == InputKind::Precompiled)
    return true;

  Preprocessor &PP = CI.getPreprocessor();
  PP.AddPragmaHandler(new EmptyPragmaHandler("mulle_objc_macro_push"));
  PP.AddPragmaHandler(new EmptyPragmaHandler("mulle_objc_macro_pop"));

  auto MainFile = CI.getFileManager().getOptionalFileRef(Input.getFile());
  if (!MainFile)
    return true;

  StringRef MainFileName = MainFile->getName();
  std::string Text;
  if (!MulleMacroReadMainFile(CI, MainFileName, Text))
    return true;

  bool Changed = false;
  if (!MulleMacroExpandMainFile(CI, MainFileName, Text, Changed,
                                CI.getInvocation()))
    return true;
  if (!Changed)
    return true;

  auto Buffer = llvm::MemoryBuffer::getMemBufferCopy(Text, MainFileName);
  SourceManager &SM = CI.getSourceManager();
  SM.overrideFileContents(*MainFile, std::move(Buffer));

  // The original main-file SLocEntry was sized for the unexpanded text.  A
  // longer expansion would put trailing source locations past that entry and
  // into the next SLocEntry (usually <built-in>), producing ranges that span
  // files.  Create a fresh FileID for the same file entry now that its
  // ContentCache holds the expanded buffer.
  FileID ExpandedMainFID =
      SM.createFileID(*MainFile, SourceLocation(), SrcMgr::C_User);
  if (ExpandedMainFID.isValid())
    SM.setMainFileID(ExpandedMainFID);
  return true;
}
// @mulle-objc@ emit-c selective macro expansion entry <

// ---------------------------------------------------------------------------
// Emit OBJC_CLASS_LOADS data structures
// ---------------------------------------------------------------------------
// @mulle-objc@ emit-c: protocol list order >
// The runtime requires protocolids in ascending order and asserts on load.
std::string RewriteMulleObjC::EmitProtocolList(const ObjCProtocolList &Protos) {
  if (Protos.empty())
    return "0";

  std::vector<std::pair<uint32_t, std::string>> Entries;
  Entries.reserve(Protos.size());
  for (auto *P : Protos) {
    std::string Name = P->getNameAsString();
    Entries.push_back({MulleObjCUniqueIdHashForString(Name), Name});
  }
  std::sort(Entries.begin(), Entries.end(),
            [](const auto &A, const auto &B) {
              if (A.first != B.first)
                return A.first < B.first;
              return A.second < B.second;
            });

  std::string S;
  llvm::raw_string_ostream L(S);
  L << "(struct _mulle_objc_protocollist *) &(struct { unsigned int n_protocols; struct _mulle_objc_protocol protocols["
    << Entries.size() << "]; }){\n"
    << "      .n_protocols = " << Entries.size() << ",\n"
    << "      .protocols   =\n      {\n";
  for (const auto &E : Entries) {
    L << "         { .protocolid = (mulle_objc_protocolid_t) 0x";
    L.write_hex(E.first);
    L << "U, .name = \"" << E.second << "\" },\n";
  }
  L << "      }\n   }";
  return S;
}
// @mulle-objc@ emit-c: protocol list order <

// @mulle-objc@ emit-c: property list order >
// The runtime binary-searches property lists, so emit them by ascending id.
std::string RewriteMulleObjC::EmitPropertyList(
    const SmallVectorImpl<ObjCPropertyDecl *> &Props,
    const Decl *Container) {
  if (Props.empty())
    return "0";

  std::vector<std::pair<uint32_t, ObjCPropertyDecl *>> Entries;
  Entries.reserve(Props.size());
  for (auto *PD : Props)
    Entries.push_back(
        {MulleObjCUniqueIdHashForString(PD->getNameAsString()), PD});
  std::sort(Entries.begin(), Entries.end(),
            [](const auto &A, const auto &B) {
              if (A.first != B.first)
                return A.first < B.first;
              return A.second->getNameAsString() < B.second->getNameAsString();
            });

  std::string S;
  llvm::raw_string_ostream L(S);
  L << "(struct _mulle_objc_propertylist *) &(struct { unsigned int n_properties; struct _mulle_objc_property properties["
    << Entries.size() << "]; }){\n"
    << "      .n_properties = " << Entries.size() << ",\n"
    << "      .properties   =\n      {\n";
  for (const auto &E : Entries) {
    ObjCPropertyDecl *PD = E.second;
    ObjCIvarDecl *IVar = PD->getPropertyIvarDecl();
    std::string ivarName = IVar ? IVar->getNameAsString()
                                : "_" + PD->getNameAsString();
    uint32_t ivarId = MulleObjCUniqueIdHashForString(ivarName);
    uint32_t getterId =
        MulleObjCUniqueIdHashForString(PD->getGetterName().getAsString());
    uint32_t setterId =
        PD->isReadOnly()
            ? 0
            : MulleObjCUniqueIdHashForString(PD->getSetterName().getAsString());
    std::string sig = Context->getObjCEncodingForPropertyDecl(PD, Container);
    L << "         { .propertyid = (mulle_objc_propertyid_t) 0x";
    L.write_hex(E.first);
    L << "U,\n           .ivarid     = (mulle_objc_ivarid_t) 0x";
    L.write_hex(ivarId);
    L << "U,\n           .name       = \"" << PD->getNameAsString() << "\",\n"
      << "           .signature  = \"" << MulleObjCEscapeCString(sig) << "\",\n"
      << "           .getter     = (mulle_objc_methodid_t) 0x";
    L.write_hex(getterId);
    L << "U,\n           .setter     = (mulle_objc_methodid_t) 0x";
    L.write_hex(setterId);
    L << "U" << MulleObjCPropertyBitsInitializer(PD, setterId) << " },\n";
  }
  L << "      }\n   }";
  return S;
}
// @mulle-objc@ emit-c: property list order <

std::string RewriteMulleObjC::EmitLoadClassList() {
  if (LoadClasses.empty()) return "";

  // Filter out protocol classes
  std::vector<ObjCImplementationDecl *> RegularClasses;
  for (auto *D : LoadClasses) {
    ObjCInterfaceDecl *ID = D->getClassInterface();
    if (!ID->isMixin())
      RegularClasses.push_back(D);
  }
  if (RegularClasses.empty()) return "";

  std::string Out;
  llvm::raw_string_ostream OS(Out);

  std::vector<std::string> ClassVarNames;

  for (auto *D : RegularClasses) {
    ObjCInterfaceDecl *ID = D->getClassInterface();
    std::string ClassName = ID->getNameAsString();
    std::string VarBase    = "OBJC_CLASS___" + ClassName;
    std::string VarAsmName = "OBJC_CLASS_$_" + ClassName;
    ClassVarNames.push_back(VarBase);

    uint32_t classId    = MulleObjCUniqueIdHashForString(ClassName);
    uint32_t classIvarHash = MulleObjCUniqueIdHashForString(
        ID->getIvarHashString(*Context));

    ObjCInterfaceDecl *Super = ID->getSuperClass();
    std::string superName   = Super ? Super->getNameAsString() : "";
    uint32_t superId        = Super ? MulleObjCUniqueIdHashForString(superName) : 0;
    uint32_t superIvarHash  = Super ? MulleObjCUniqueIdHashForString(
        Super->getIvarHashString(*Context)) : 0;

    // @mulle-objc@ class interface: class property ivars are classpair storage >
    std::vector<ObjCIvarDecl *> OwnIvars;
    for (auto *IV : ID->ivars()) {
      bool IsClassPropertyIvar = false;
      for (auto *PD : ID->class_properties())
        if (PD->getPropertyIvarDecl() == IV) {
          IsClassPropertyIvar = true;
          break;
        }
      if (!IsClassPropertyIvar)
        OwnIvars.push_back(IV);
    }
    // @mulle-objc@ class interface: class property ivars are classpair storage <
    std::vector<ObjCMethodDecl *> IMethods, CMethods;
    for (auto *M : D->methods())
      (M->isInstanceMethod() ? IMethods : CMethods).push_back(M);


    auto sortMethods = [](ObjCMethodDecl *A, ObjCMethodDecl *B) {
      return MulleObjCUniqueIdHashForString(A->getSelector().getAsString())
           < MulleObjCUniqueIdHashForString(B->getSelector().getAsString());
    };
    std::sort(IMethods.begin(), IMethods.end(), sortMethods);
    std::sort(CMethods.begin(), CMethods.end(), sortMethods);

    // @mulle-objc@ class interface: class property layout and accessors >
    struct SynthMethod { std::string sel; std::string sig; std::string cname; uint32_t bits; };

    struct ClassIvarEntry {
      ObjCPropertyDecl *PD;
      uint64_t Offset;
    };
    std::vector<ClassIvarEntry> OwnClassIvars;
    uint64_t ClassInstanceSize = 0;
    {
      std::vector<ObjCInterfaceDecl *> Hierarchy;
      for (ObjCInterfaceDecl *C = ID; C; C = C->getSuperClass())
        Hierarchy.push_back(C);
      std::reverse(Hierarchy.begin(), Hierarchy.end());

      for (ObjCInterfaceDecl *C : Hierarchy) {
        for (ObjCPropertyDecl *PD : C->class_properties()) {
          uint64_t Align =
             Context->getTypeAlignInChars(PD->getType()).getQuantity();
          if (Align == 0)
            Align = 1;
          ClassInstanceSize =
             (ClassInstanceSize + Align - 1) / Align * Align;
          if (C == ID)
            OwnClassIvars.push_back({PD, ClassInstanceSize});
          ClassInstanceSize +=
             Context->getTypeSizeInChars(PD->getType()).getQuantity();
        }
      }
    }

    std::vector<SynthMethod> ExtraCMethods;
    std::string ClassPropertyFns;
    llvm::raw_string_ostream CProps(ClassPropertyFns);
    for (auto &Entry : OwnClassIvars) {
      ObjCPropertyDecl *PD = Entry.PD;
      uint64_t Offset = Entry.Offset;
      std::string TypeName = PrintType(PD->getType());
      std::string TypeEnc;
      Context->getObjCEncodingForType(PD->getType(), TypeEnc);

      auto MakeCName = [&](Selector Sel) {
        std::string Name = ClassName + "_cm_";
        std::string S = Sel.getAsString();
        for (char &Ch : S)
          if (Ch == ':')
            Ch = '_';
        Name += S;
        return Name;
      };

      Selector GetterSel = PD->getGetterName();
      if (!D->getClassMethod(GetterSel)) {
        std::string CName = MakeCName(GetterSel);
        CProps << "static void *" << CName
               << "(void *self, mulle_objc_methodid_t _cmd, void *_param)\n"
               << "{\n"
               << "   " << TypeName << " *p;\n"
               << "   " << TypeName << " v;\n"
               << "   mulle_objc_infraclass_lock_classproperty( self);\n"
               << "   p = (" << TypeName
               << " *) ((char *) self + MULLE_OBJC_CLASSPAIR_IVAR_BASE + "
               << Offset << ");\n"
               << "   v = *p;\n"
               << "   mulle_objc_infraclass_unlock_classproperty( self);\n";
        if (Context->typeNeedsMetaABIAlloca(PD->getType()))
          CProps << "   *(" << TypeName << " *) _param = v;\n"
                 << "   return( _param);\n";
        else if (PD->getType()->isIntegerType())
          CProps << "   return( (void *) (intptr_t) v);\n";
        else if (PD->getType()->hasPointerRepresentation())
          CProps << "   return( (void *) v);\n";
        else
          CProps << "   return( *((void **) &v));\n";
        CProps << "}\n\n";
        ExtraCMethods.push_back({GetterSel.getAsString(),
                                 LangOpts.ObjCEncodeNoOffsets
                                     ? TypeEnc + "@:"
                                     : TypeEnc + "16@0:8",
                                 CName, 0x00400000});
      }

      if (!PD->isReadOnly() && !D->getClassMethod(PD->getSetterName())) {
        Selector SetterSel = PD->getSetterName();
        std::string CName = MakeCName(SetterSel);
        bool Packed = !Context->typeNeedsMetaABIAlloca(PD->getType(), true);
        std::string ParamValue =
            Packed ? MulleObjCMetaABIPackedValueExpr(PD->getType(), TypeName,
                                                     "_param")
                   : "*(" + TypeName + " *)_param";
        CProps << "static void *" << CName
               << "(void *self, mulle_objc_methodid_t _cmd, void *_param)\n"
               << "{\n"
               << "   " << TypeName << " *p;\n"
               << "   mulle_objc_infraclass_lock_classproperty( self);\n"
               << "   p = (" << TypeName
               << " *) ((char *) self + MULLE_OBJC_CLASSPAIR_IVAR_BASE + "
               << Offset << ");\n"
               << "   *p = " << ParamValue << ";\n"
               << "   mulle_objc_infraclass_unlock_classproperty( self);\n"
               << "   return( 0);\n"
               << "}\n\n";
        ExtraCMethods.push_back({SetterSel.getAsString(),
                                 LangOpts.ObjCEncodeNoOffsets
                                     ? "v@:" + TypeEnc
                                     : "v20@0:8" + TypeEnc + "16",
                                 CName, 0x01400000});
      }
    }
    // @mulle-objc@ class interface: class property layout and accessors <
    // Helper: compute method descriptor bits (mirrors CGObjCMulleRuntime)
    // @mulle-objc@ method bits >
    // (calls MethodBits member function)
    // @mulle-objc@ method bits <

    // Helper: emit ivar list as compound literal (or "0")
    auto EmitIvarList = [&]() -> std::string {
      if (OwnIvars.empty()) return "0";
      std::string S;
      llvm::raw_string_ostream L(S);
      L << "(struct _mulle_objc_ivarlist *) &(struct { unsigned int n_ivars; struct _mulle_objc_ivar ivars["
        << OwnIvars.size() << "]; }){\n"
        << "      .n_ivars = " << OwnIvars.size() << ",\n"
        << "      .ivars   =\n      {\n";
      for (auto *IV : OwnIvars) {
        std::string ivarName = IV->getNameAsString();
        std::string ivarEnc  = ObjCEncodeType(IV->getType());
        uint32_t ivarId = MulleObjCUniqueIdHashForString(ivarName + ":" + ivarEnc);
        std::string offset = IV->isBitField()
            ? "0"
            // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef >
            : "(int) __builtin_offsetof(OBJC_CLASS_" + ClassName + ", " + ivarName + ")";
            // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef <
        L << "         { .descriptor = { .ivarid    = (mulle_objc_ivarid_t) 0x";
        L.write_hex(ivarId);
        L << "U,\n"
          << "                           .name      = \"" << ivarName << "\",\n"
          << "                           .signature = \"" << MulleObjCEscapeCString(ivarEnc) << "\" },\n"
          << "           .offset    = " << offset << " },\n";
      }
      L << "      }\n   }";
      return S;
    };

    // @mulle-objc@ class interface: class variable ivar list >
    auto EmitClassIvarList = [&]() -> std::string {
      if (OwnClassIvars.empty()) return "0";
      std::string S;
      llvm::raw_string_ostream L(S);
      L << "(struct _mulle_objc_ivarlist *) &(struct { unsigned int n_ivars; struct _mulle_objc_ivar ivars["
        << OwnClassIvars.size() << "]; }){\n"
        << "      .n_ivars = " << OwnClassIvars.size() << ",\n"
        << "      .ivars   =\n      {\n";
      for (auto &Entry : OwnClassIvars) {
        ObjCPropertyDecl *PD = Entry.PD;
        std::string IvarName = "_" + PD->getNameAsString();
        std::string IvarEnc  = ObjCEncodeType(PD->getType());
        uint32_t IvarId =
            MulleObjCUniqueIdHashForString(IvarName);
        L << "         { .descriptor = { .ivarid    = (mulle_objc_ivarid_t) 0x";
        L.write_hex(IvarId);
        L << "U,\n"
          << "                           .name      = \"" << IvarName << "\",\n"
          << "                           .signature = \"" << MulleObjCEscapeCString(IvarEnc) << "\" },\n"
          << "           .offset    = (int) " << Entry.Offset << " },\n";
      }
      L << "      }\n   }";
      return S;
    };
    // @mulle-objc@ class interface: class variable ivar list <
    // Helper: emit method list as compound literal (or "0")
    auto EmitMethodListInline = [&](const std::vector<ObjCMethodDecl *> &Methods,
                                    uint32_t catId,
                                    const std::vector<SynthMethod> &Extra = {}) -> std::string {
      // Build unified list of (selId, entry-string) pairs, then sort by selId
      struct MethodEntry { uint32_t selId; std::string text; };
      std::vector<MethodEntry> AllEntries;

      for (auto *M : Methods) {
        std::string sel = M->getSelector().getAsString();
        uint32_t selId  = MulleObjCUniqueIdHashForString(sel);
        std::string cname;
        if (M->isAlias()) {
          const ObjCMethodDecl *TM = M;
          while (TM->isAlias() && TM->getAliasMethod())
            TM = TM->getAliasMethod();
          if (TM->isAlias() && TM->getAliasFunction())
            cname = TM->getAliasFunction()->getNameAsString();
          else if (TM != M) {
            const ObjCInterfaceDecl *TargetClass = TM->getClassInterface();
            cname = MethodCName(TM, TargetClass ? TargetClass
                                                : D->getClassInterface());
          }
          else if (auto *FD = M->getAliasFunction())
            cname = FD->getNameAsString();
        }
        if (cname.empty()) cname = MethodCName(M, D->getClassInterface());
        std::string methSig = Context->getObjCEncodingForMethodDecl(M);
        std::string E;
        llvm::raw_string_ostream EOS(E);
        EOS << "         { .descriptor = { .methodid  = (mulle_objc_methodid_t) 0x";
        EOS.write_hex(selId);
        EOS << "U,\n"
            << "                           .signature = \"" << MulleObjCEscapeCString(methSig) << "\",\n"
            << "                           .name      = \"" << sel << "\",\n"
            << "                           .bits      = 0x";
        EOS.write_hex(MethodBits(M));
        EOS << " },\n"
            << "           .value      = (mulle_objc_implementation_t) " << cname << " },\n";
        AllEntries.push_back({selId, E});
      }
      for (const auto &SM : Extra) {
        uint32_t selId = MulleObjCUniqueIdHashForString(SM.sel);
        std::string E;
        llvm::raw_string_ostream EOS(E);
        EOS << "         { .descriptor = { .methodid  = (mulle_objc_methodid_t) 0x";
        EOS.write_hex(selId);
        EOS << "U,\n"
            << "                           .signature = \"" << MulleObjCEscapeCString(SM.sig) << "\",\n"
            << "                           .name      = \"" << SM.sel << "\",\n"
            << "                           .bits      = 0x";
        EOS.write_hex(SM.bits);
        EOS << " },\n"
            << "           .value      = (mulle_objc_implementation_t) " << SM.cname << " },\n";
        AllEntries.push_back({selId, E});
      }

      if (AllEntries.empty()) return "0";
      std::sort(AllEntries.begin(), AllEntries.end(),
                [](const MethodEntry &A, const MethodEntry &B) { return A.selId < B.selId; });

      std::string S;
      llvm::raw_string_ostream L(S);
      L << "(struct _mulle_objc_methodlist *) &(struct { unsigned int n_methods; struct _mulle_objc_loadcategory *loadcategory;"
           " struct _mulle_objc_method methods[" << AllEntries.size() << "]; }){\n"
        << "      .n_methods    = " << AllEntries.size() << ",\n"
        << "      .loadcategory = ";
      if (catId) { L << "(struct _mulle_objc_loadcategory *) 0x"; L.write_hex(catId); L << "U"; }
      else L << "0";
      L << ",\n      .methods      =\n      {\n";
      for (const auto &E : AllEntries)
        L << E.text;
      L << "      }\n   }";
      return S;
    };

    // Helper: emit protocol list as compound literal (or "0")
    auto EmitProtoList = [&]() -> std::string {
      return EmitProtocolList(ID->getReferencedProtocols());
    };

    // Helper: emit mixinids array as compound literal (or "0")
    auto EmitMixinIds = [&]() -> std::string {
      auto &Protos = ID->getReferencedProtocols();
      std::vector<std::pair<uint32_t,std::string>> PCIds;
      for (auto *P : Protos) {
        ObjCInterfaceDecl *PI = nullptr;
        auto Results = Context->getTranslationUnitDecl()->lookup(
            DeclarationName(&Context->Idents.get(P->getName())));
        for (auto *R : Results)
          if ((PI = dyn_cast<ObjCInterfaceDecl>(R))) break;
        if (PI && PI->isMixin())
          PCIds.push_back({MulleObjCUniqueIdHashForString(P->getNameAsString()),
                           P->getNameAsString()});
      }
      if (PCIds.empty()) return "0";
      std::string S;
      llvm::raw_string_ostream L(S);
      L << "(mulle_objc_classid_t []){\n";
      for (auto &PC : PCIds) {
        L << "      (mulle_objc_classid_t) 0x";
        L.write_hex(PC.first);
        L << "U, /* " << PC.second << " */\n";
      }
      L << "      (mulle_objc_classid_t) 0\n   }";
      return S;
    };

    // Helper: emit property list as compound literal (or "0")
    // @mulle-objc@ class interface: class property list >
    auto EmitPropList = [&](bool IsClassProperty) -> std::string {
      SmallVector<ObjCPropertyDecl *, 8> Props;
      for (auto *PD : ID->properties())
        if (PD->isClassProperty() == IsClassProperty)
          Props.push_back(PD);
      return EmitPropertyList(Props, D);
    };
    // @mulle-objc@ class interface: class property list <

    // @mulle-objc@ class interface: class property accessors >
    OS << ClassPropertyFns;
    // @mulle-objc@ class interface: class property accessors <
    // --- loadclass struct (new field order: base fields first) ---
    OS << "static struct _mulle_objc_loadclass " << VarBase
       << (LangOpts.ObjCNoAsmNames ? "" : " __asm__(\"\\\"" + VarAsmName + "\\\"\")")
       << " __attribute__((used,section(\".data.objc.objc_load_info\"))) =\n{\n"
       << "   .base =\n   {\n"
       << "      .classid          = (mulle_objc_classid_t) 0x"; OS.write_hex(classId);
    OS << "U,\n"
       << "      .classname        = \"" << ClassName << "\",\n"
       // @mulle-objc@ class interface: emit class-side methods and properties >
       << "      .classmethods     = "
       << EmitMethodListInline(CMethods, 0, ExtraCMethods) << ",\n"
       << "      .instancemethods  = " << EmitMethodListInline(IMethods, 0) << ",\n"
       << "      .classproperties  = " << EmitPropList(true) << ",\n"
       << "      .properties       = " << EmitPropList(false) << ",\n"
       // @mulle-objc@ class interface: emit class-side methods and properties <
       << "      .protocols        = " << EmitProtoList() << ",\n"
       // @mulle-objc@ origin >
       << "#ifndef __OPTIMIZE__\n"
       << "      .origin           = (char *) __FILE__,\n"
       << "#else\n"
       << "      .origin           = 0,\n"
       << "#endif\n"
       // @mulle-objc@ origin <
       << "   },\n"
       << "   .classivarhash    = (mulle_objc_hash_t) 0x"; OS.write_hex(classIvarHash);
    OS << "U,\n"
       << "   .superclassid     = (mulle_objc_classid_t) 0x"; OS.write_hex(superId);
    OS << "U,\n"
       << "   .superclassname   = " << (superName.empty() ? "0" : "\"" + superName + "\"") << ",\n"
       << "   .superclassivarhash = (mulle_objc_hash_t) 0x"; OS.write_hex(superIvarHash);
    OS << "U,\n"
       << "   .fastclassindex   = -1,\n"
       // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef >
       << "   .instancesize     = " << (OwnIvars.empty() ? "0" : "(int) sizeof(OBJC_CLASS_" + ClassName + ")") << ",\n"
       // @mulle-objc@ use OBJC_CLASS_ prefix for class typedef <
       // @mulle-objc@ class interface: emit class-side storage >
       << "   .classinstancesize = (int) " << ClassInstanceSize << ",\n"
       << "   .instancevariables = " << EmitIvarList() << ",\n"
       << "   .classvariables = " << EmitClassIvarList() << ",\n"
       // @mulle-objc@ class interface: emit class-side storage <
       << "   .mixinids = " << EmitMixinIds() << "\n"
       << "};\n";
  }

  // --- class list ---
  OS << "static struct {\n"
     << "  unsigned int n_loadclasses;\n"
     << "  struct _mulle_objc_loadclass *loadclasses[" << ClassVarNames.size() << "];\n"
     << "} OBJC_CLASS_LOADS"
     << " __attribute__((used,section(\".data.objc.objc_load_info\"))) =\n{\n"
     << "   .n_loadclasses = " << ClassVarNames.size() << ",\n"
     << "   .loadclasses   =\n   {";
  for (unsigned i = 0; i < ClassVarNames.size(); ++i) {
    if (i) OS << ",";
    OS << "\n      &" << ClassVarNames[i];
  }
  OS << "\n   }\n};\n";

  return Out;
}


// ---------------------------------------------------------------------------
// Emit OBJC_MIXIN_LOADS data structures
// ---------------------------------------------------------------------------
std::string RewriteMulleObjC::EmitLoadMixinList() {
  if (LoadClasses.empty()) return "";

  // Filter to only protocol classes
  std::vector<ObjCImplementationDecl *> Mixins;
  for (auto *D : LoadClasses) {
    ObjCInterfaceDecl *ID = D->getClassInterface();
    if (ID->isMixin())
      Mixins.push_back(D);
  }
  if (Mixins.empty()) return "";

  std::string Out;
  llvm::raw_string_ostream OS(Out);

  std::vector<std::string> MixinVarNames;

  for (auto *D : Mixins) {
    ObjCInterfaceDecl *ID = D->getClassInterface();
    std::string ClassName = ID->getNameAsString();
    std::string VarBase    = "OBJC_CLASS___" + ClassName;
    std::string VarAsmName = "OBJC_CLASS_$_" + ClassName;
    MixinVarNames.push_back(VarBase);

    uint32_t classId = MulleObjCUniqueIdHashForString(ClassName);

    std::vector<ObjCMethodDecl *> IMethods, CMethods;
    for (auto *M : D->methods())
      (M->isInstanceMethod() ? IMethods : CMethods).push_back(M);


    auto sortMethods = [](ObjCMethodDecl *A, ObjCMethodDecl *B) {
      return MulleObjCUniqueIdHashForString(A->getSelector().getAsString())
           < MulleObjCUniqueIdHashForString(B->getSelector().getAsString());
    };
    std::sort(IMethods.begin(), IMethods.end(), sortMethods);
    std::sort(CMethods.begin(), CMethods.end(), sortMethods);

    auto EmitMethodListInline = [&](const std::vector<ObjCMethodDecl *> &Methods,
                                    uint32_t catId) -> std::string {
      if (Methods.empty()) return "0";
      std::string S;
      llvm::raw_string_ostream L(S);
      L << "(struct _mulle_objc_methodlist *) &(struct { unsigned int n_methods; struct _mulle_objc_loadcategory *loadcategory;"
           " struct _mulle_objc_method methods[" << Methods.size() << "]; }){\n"
        << "      .n_methods    = " << Methods.size() << ",\n"
        << "      .loadcategory = ";
      if (catId) { L << "(struct _mulle_objc_loadcategory *) 0x"; L.write_hex(catId); L << "U"; }
      else L << "0";
      L << ",\n      .methods      =\n      {\n";
      for (auto *M : Methods) {
        std::string sel = M->getSelector().getAsString();
        uint32_t selId  = MulleObjCUniqueIdHashForString(sel);
        std::string cname;
        if (M->isAlias()) {
          // Follow alias chain to terminal method or C function.
          const ObjCMethodDecl *TM = M;
          while (TM->isAlias() && TM->getAliasMethod())
            TM = TM->getAliasMethod();
          if (TM->isAlias() && TM->getAliasFunction())
            cname = TM->getAliasFunction()->getNameAsString();
          else if (TM != M) {
            const ObjCInterfaceDecl *TargetClass = TM->getClassInterface();
            cname = MethodCName(TM, TargetClass ? TargetClass
                                                : D->getClassInterface());
          }
          else if (auto *FD = M->getAliasFunction())
            cname = FD->getNameAsString();
        }
        if (cname.empty()) cname = MethodCName(M, D->getClassInterface());
        std::string methSig = Context->getObjCEncodingForMethodDecl(M);
        L << "         { .descriptor = { .methodid  = (mulle_objc_methodid_t) 0x";
        L.write_hex(selId);
        L << "U,\n"
          << "                           .signature = \"" << MulleObjCEscapeCString(methSig) << "\",\n"
          << "                           .name      = \"" << sel << "\",\n";
        L << "                           .bits      = 0x";
        L.write_hex(MethodBits(M));
        L << " },\n"
          << "           .value      = (mulle_objc_implementation_t) " << cname << " },\n";
      }
      L << "      }\n   }";
      return S;
    };

    auto EmitProtoList = [&]() -> std::string {
      return EmitProtocolList(ID->getReferencedProtocols());
    };

    auto EmitPropList = [&]() -> std::string {
      SmallVector<ObjCPropertyDecl *, 8> Props(ID->instance_properties());
      return EmitPropertyList(Props, D);
    };

    // --- loadmixin struct (base fields only) ---
    OS << "static struct _mulle_objc_loadmixin " << VarBase
       << (LangOpts.ObjCNoAsmNames ? "" : " __asm__(\"\\\"" + VarAsmName + "\\\"\")")
       << " __attribute__((used,section(\".data.objc.objc_load_info\"))) =\n{\n"
       << "   .base =\n   {\n"
       << "      .classid          = (mulle_objc_classid_t) 0x"; OS.write_hex(classId);
    OS << "U,\n"
       << "      .classname        = \"" << ClassName << "\",\n"
       << "      .classmethods     = " << EmitMethodListInline(CMethods, 0) << ",\n"
       << "      .instancemethods  = " << EmitMethodListInline(IMethods, 0) << ",\n"
       << "      .properties       = " << EmitPropList() << ",\n"
       << "      .protocols        = " << EmitProtoList() << ",\n"
       << "#ifndef __OPTIMIZE__\n"
       << "      .origin           = (char *) __FILE__,\n"
       << "#else\n"
       << "      .origin           = 0\n"
       << "#endif\n"
       << "   }\n"
       << "};\n";
  }

  // --- mixin list ---
  OS << "static struct {\n"
     << "  unsigned int n_loadmixins;\n"
     << "  struct _mulle_objc_loadmixin *loadmixins[" << MixinVarNames.size() << "];\n"
     << "} OBJC_MIXIN_LOADS"
     << " __attribute__((used,section(\".data.objc.objc_load_info\"))) =\n{\n"
     << "   .n_loadmixins = " << MixinVarNames.size() << ",\n"
     << "   .loadmixins   =\n   {";
  for (unsigned i = 0; i < MixinVarNames.size(); ++i) {
    if (i) OS << ",";
    OS << "\n      &" << MixinVarNames[i];
  }
  OS << "\n   }\n};\n";

  return Out;
}


// ---------------------------------------------------------------------------
// Emit OBJC_CATEGORY_LOADS data structures
// ---------------------------------------------------------------------------
std::string RewriteMulleObjC::EmitLoadCategoryList() {
  if (LoadCategories.empty()) return "";

  std::string Out;
  llvm::raw_string_ostream OS(Out);
  std::vector<std::string> CatVarNames;

  for (auto *D : LoadCategories) {
    ObjCInterfaceDecl *ID  = D->getClassInterface();
    std::string ClassName  = ID->getNameAsString();
    std::string CatName    = D->getName().str();
    std::string VarBase    = "OBJC_CATEGORY___" + ClassName + "_" + CatName;
    std::string VarAsmName = "OBJC_CATEGORY_$_" + ClassName + "_" + CatName;
    CatVarNames.push_back(VarBase);

    uint32_t catId   = MulleObjCUniqueIdHashForString(CatName);
    uint32_t classId = MulleObjCUniqueIdHashForString(ClassName);
    uint32_t classIvarHash = MulleObjCUniqueIdHashForString(
        ID->getIvarHashString(*Context));

    std::vector<ObjCMethodDecl *> IMethods, CMethods;
    for (auto *M : D->methods())
      (M->isInstanceMethod() ? IMethods : CMethods).push_back(M);
    {
      auto sortMethods = [](ObjCMethodDecl *A, ObjCMethodDecl *B) {
        return MulleObjCUniqueIdHashForString(A->getSelector().getAsString())
             < MulleObjCUniqueIdHashForString(B->getSelector().getAsString());
      };
      std::sort(IMethods.begin(), IMethods.end(), sortMethods);
      std::sort(CMethods.begin(), CMethods.end(), sortMethods);
    }

    auto EmitMethodList = [&](const std::vector<ObjCMethodDecl *> &Methods,
                               uint32_t catId) -> std::string {
      if (Methods.empty()) return "0";
      std::string S;
      llvm::raw_string_ostream L(S);
      L << "(struct _mulle_objc_methodlist *) &(struct { unsigned int n_methods; struct _mulle_objc_loadcategory *loadcategory;"
           " struct _mulle_objc_method methods[" << Methods.size() << "]; }){\n"
        << "      .n_methods    = " << Methods.size() << ",\n"
        << "      .loadcategory = ";
      if (catId) { L << "(struct _mulle_objc_loadcategory *) 0x"; L.write_hex(catId); L << "U"; }
      else L << "0";
      L << ",\n      .methods      =\n      {\n";
      for (auto *M : Methods) {
        std::string sel = M->getSelector().getAsString();
        uint32_t selId  = MulleObjCUniqueIdHashForString(sel);
        std::string cname;
        if (M->isAlias()) {
          // Follow alias chain to terminal method or C function.
          const ObjCMethodDecl *TM = M;
          while (TM->isAlias() && TM->getAliasMethod())
            TM = TM->getAliasMethod();
          if (TM->isAlias() && TM->getAliasFunction())
            cname = TM->getAliasFunction()->getNameAsString();
          else if (TM != M) {
            const ObjCInterfaceDecl *TargetClass = TM->getClassInterface();
            cname = MethodCName(TM, TargetClass ? TargetClass
                                                : D->getClassInterface());
          }
          else if (auto *FD = M->getAliasFunction())
            cname = FD->getNameAsString();
        }
        if (cname.empty()) cname = MethodCName(M, D->getClassInterface());
        std::string methSig = Context->getObjCEncodingForMethodDecl(M);
        L << "         { .descriptor = { .methodid  = (mulle_objc_methodid_t) 0x";
        L.write_hex(selId);
        L << "U,\n"
          << "                           .signature = \"" << MulleObjCEscapeCString(methSig) << "\",\n"
          << "                           .name      = \"" << sel << "\",\n";
        L << "                           .bits      = 0x";
        L.write_hex(MethodBits(M));
        L << " },\n"
          << "           .value      = (mulle_objc_implementation_t) " << cname << " },\n";
      }
      L << "      }\n   }";
      return S;
    };

    ObjCCategoryDecl *CatDecl = D->getCategoryDecl();

    auto EmitCatProtoList = [&]() -> std::string {
      if (!CatDecl) return "0";
      return EmitProtocolList(CatDecl->getReferencedProtocols());
    };

    auto EmitCatMixinIds = [&]() -> std::string {
      if (!CatDecl) return "0";
      std::vector<std::pair<uint32_t,std::string>> PCIds;
      for (auto *P : CatDecl->getReferencedProtocols()) {
        ObjCInterfaceDecl *PI = nullptr;
        auto Results = Context->getTranslationUnitDecl()->lookup(
            DeclarationName(&Context->Idents.get(P->getName())));
        for (auto *R : Results)
          if ((PI = dyn_cast<ObjCInterfaceDecl>(R))) break;
        if (PI && PI->isMixin())
          PCIds.push_back({MulleObjCUniqueIdHashForString(P->getNameAsString()),
                           P->getNameAsString()});
      }
      if (PCIds.empty()) return "0";
      std::string S;
      llvm::raw_string_ostream L(S);
      L << "(mulle_objc_classid_t []){\n";
      for (auto &PC : PCIds) {
        L << "      (mulle_objc_classid_t) 0x";
        L.write_hex(PC.first);
        L << "U, /* " << PC.second << " */\n";
      }
      L << "      (mulle_objc_classid_t) 0\n   }";
      return S;
    };

    auto EmitCatPropList = [&]() -> std::string {
      if (!CatDecl) return "0";
      SmallVector<ObjCPropertyDecl *, 8> CatProps(CatDecl->instance_properties());
      return EmitPropertyList(CatProps, D);
    };

    OS << "static struct _mulle_objc_loadcategory " << VarBase
       << (LangOpts.ObjCNoAsmNames ? "" : " __asm__(\"\\\"" + VarAsmName + "\\\"\")")
       << " __attribute__((used,section(\".data.objc.objc_load_info\"))) =\n{\n"
       << "   .categoryid       = (mulle_objc_categoryid_t) 0x"; OS.write_hex(catId);
    OS << "U,\n"
       << "   .categoryname     = \"" << CatName << "\",\n"
       << "   .classid          = (mulle_objc_classid_t) 0x"; OS.write_hex(classId);
    OS << "U,\n"
       << "   .classname        = \"" << ClassName << "\",\n"
       << "   .classivarhash    = (mulle_objc_hash_t) 0x"; OS.write_hex(classIvarHash);
    OS << "U,\n"
       << "   .classmethods     = " << EmitMethodList(CMethods, catId) << ",\n"
       << "   .instancemethods  = " << EmitMethodList(IMethods, catId) << ",\n"
       << "   .properties       = " << EmitCatPropList() << ",\n"
       << "   .protocols        = " << EmitCatProtoList() << ",\n"
       << "   .mixinids = " << EmitCatMixinIds() << ",\n"
       // @mulle-objc@ origin >
       << "#ifndef __OPTIMIZE__\n"
       << "   .origin           = (char *) __FILE__,\n"
       << "#else\n"
       << "   .origin           = 0\n"
       << "#endif\n"
       // @mulle-objc@ origin <
       << "};\n";
  }

  OS << "static struct {\n"
     << "  unsigned int n_loadcategories;\n"
     << "  struct _mulle_objc_loadcategory *loadcategories[" << CatVarNames.size() << "];\n"
     << "} OBJC_CATEGORY_LOADS"
     << " __attribute__((used,section(\".data.objc.objc_load_info\"))) =\n{\n"
     << "   .n_loadcategories = " << CatVarNames.size() << ",\n"
     << "   .loadcategories   =\n   {";
  for (unsigned i = 0; i < CatVarNames.size(); ++i) {
    if (i) OS << ",";
    OS << "\n      &" << CatVarNames[i];
  }
  OS << "\n   }\n};\n";
  return Out;
}


std::string RewriteMulleObjC::EmitHashNameList() {
  if (LoadClasses.empty()) return "";

  std::map<uint32_t, std::string> entries;
  auto add = [&](const std::string &s) {
    entries[MulleObjCUniqueIdHashForString(s)] = s;
  };

  for (auto *D : LoadCategories) {
    add(D->getName().str());
    for (auto *M : D->methods())
      add(M->getSelector().getAsString());
  }

  for (auto *D : LoadClasses) {
    ObjCInterfaceDecl *ID = D->getClassInterface();
    add(ID->getNameAsString());
    if (auto *Super = ID->getSuperClass())
      add(Super->getNameAsString());
    for (auto *P : ID->getReferencedProtocols())
      add(P->getNameAsString());
    // walk full ivar chain (own + inherited) for hashname coverage
    for (ObjCInterfaceDecl *C = ID; C; C = C->getSuperClass())
      for (auto *IV : C->ivars()) {
        add(IV->getNameAsString());
        add(IV->getNameAsString() + ":" + ObjCEncodeType(IV->getType()));
      }
    for (auto *M : D->methods())
      add(M->getSelector().getAsString());
  }

  std::string Out;
  llvm::raw_string_ostream OS(Out);
  OS << "static struct {\n"
     << "  unsigned int n_loadentries;\n"
     << "  struct _mulle_objc_loadhashedstring loadentries[" << entries.size() << "];\n"
     << "} OBJC_HASHNAME_LOADS"
     << " __attribute__((used,section(\".data.objc.objc_load_info\"))) =\n{\n"
     << "   .n_loadentries = " << entries.size() << ",\n"
     << "   .loadentries   =\n   {\n";
  for (auto &[h, s] : entries) {
    OS << "      { .uniqueid = (mulle_objc_uniqueid_t) 0x";
    OS.write_hex(h);
    OS << "U, .string = \"" << s << "\" },\n";
  }
  OS << "   }\n};\n";
  return Out;
}


std::unique_ptr<ASTConsumer>
clang::CreateMulleObjCRewriter(const std::string &InFile,
                               std::unique_ptr<raw_ostream> OS,
                               DiagnosticsEngine &Diags,
                               const LangOptions &LOpts,
                               bool SilenceRewriteMacroWarning,
                               Preprocessor &PP) {
  return std::make_unique<RewriteMulleObjC>(InFile, std::move(OS), Diags,
                                            LOpts, SilenceRewriteMacroWarning,
                                            PP);
}
