/*
 * 4PeekCode.cpp — syntax highlighting tables + tokenizer
 *
 * Languages and keyword tables follow javiergutierrezchamorro/4More (MIT):
 * ASM, Basic/VB, C/C++, C#, Go, HTML/XML, INI/Properties, Java, JavaScript,
 * JSON, Kotlin, Log, Markdown, Pascal, PHP, PowerShell, Python, Ruby, Rust,
 * Shell/Bash, SQL, Swift.
 *
 * The tokenizer is slice-based: the viewer feeds one visible line at a time
 * with the state (0 = code, 1 = string, 2 = block comment) carried from the
 * previous line, so a 4 MB log paints only the rows on screen.
 */

#include "4Peek.h"
#include <wchar.h>
#include <string.h>
#include <string>
#include <vector>

/* ---------- keyword tables (verbatim from 4More) ---------- */

static const WCHAR* const kKwCpp[] = {
    L"alignas",L"alignof",L"and",L"and_eq",L"asm",L"auto",
    L"bitand",L"bitor",L"bool",L"break",L"case",L"catch",
    L"char",L"char16_t",L"char32_t",L"char8_t",L"class",L"co_await",
    L"co_return",L"co_yield",L"compl",L"concept",L"const",L"const_cast",
    L"consteval",L"constexpr",L"constinit",L"continue",L"decltype",L"default",
    L"delete",L"do",L"double",L"dynamic_cast",L"else",L"enum",
    L"explicit",L"export",L"extern",L"false",L"float",L"for",
    L"friend",L"goto",L"if",L"inline",L"int",L"long",
    L"mutable",L"namespace",L"new",L"noexcept",L"not",L"not_eq",
    L"nullptr",L"operator",L"or",L"or_eq",L"private",L"protected",
    L"public",L"register",L"reinterpret_cast",L"requires",L"return",L"short",
    L"signed",L"sizeof",L"static",L"static_assert",L"static_cast",L"struct",
    L"switch",L"template",L"this",L"thread_local",L"throw",L"true",
    L"try",L"typedef",L"typeid",L"typename",L"union",L"unsigned",
    L"using",L"virtual",L"void",L"volatile",L"wchar_t",L"while",
    L"xor",L"xor_eq"
};
static const WCHAR* const kKwPascal[] = {
    L"and",L"array",L"as",L"begin",L"case",L"class",L"const",L"constructor",L"deprecated",
    L"destructor",L"dispinterface",L"div",L"do",L"downto",L"else",L"end",L"except",L"exports",
    L"file",L"finalization",L"finally",L"for",L"function",L"goto",L"if",L"implementation",
    L"implements",L"in",L"inherited",L"initialization",L"inline",L"interface",L"is",L"label",
    L"library",L"mod",L"nil",L"not",L"object",L"of",L"operator",L"or",L"out",L"packed",
    L"procedure",L"program",L"property",L"raise",L"record",L"repeat",L"resourcestring",
    L"sealed",L"set",L"shl",L"shr",L"static",L"stored",L"string",L"then",L"threadvar",L"to",
    L"try",L"type",L"unit",L"unsafe",L"until",L"uses",L"var",L"virtual",L"while",L"with",L"xor"
};
static const WCHAR* const kKwAsm[] = {
    L"adc",
    L"add",
    L"ah",
    L"al",
    L"align",
    L"and",
    L"bh",
    L"bits",
    L"bl",
    L"bswap",
    L"bt",
    L"btc",
    L"btr",
    L"bts",
    L"byte",
    L"call",
    L"ch",
    L"cl",
    L"cmova",
    L"cmovb",
    L"cmove",
    L"cmovne",
    L"cmp",
    L"cmpxchg",
    L"cpu",
    L"cpuid",
    L"db",
    L"dd",
    L"dec",
    L"default",
    L"dh",
    L"div",
    L"dl",
    L"dq",
    L"dt",
    L"dw",
    L"dword",
    L"eax",
    L"ebp",
    L"ebx",
    L"ecx",
    L"edi",
    L"edx",
    L"eip",
    L"endm",
    L"endp",
    L"equ",
    L"esi",
    L"esp",
    L"extern",
    L"fadd",
    L"far",
    L"fcmov",
    L"fcom",
    L"fcomp",
    L"fdiv",
    L"flat",
    L"fld",
    L"float",
    L"fmul",
    L"fst",
    L"fstp",
    L"fsub",
    L"fxch",
    L"global",
    L"idiv",
    L"imul",
    L"inc",
    L"include",
    L"instr",
    L"int",
    L"invoke",
    L"ja",
    L"jae",
    L"jb",
    L"jbe",
    L"je",
    L"jg",
    L"jge",
    L"jl",
    L"jle",
    L"jmp",
    L"jne",
    L"jnz",
    L"jz",
    L"lahf",
    L"lea",
    L"local",
    L"lock",
    L"lodsb",
    L"lodsw",
    L"loop",
    L"macro",
    L"mov",
    L"movsb",
    L"movsw",
    L"mul",
    L"near",
    L"neg",
    L"nop",
    L"not",
    L"offset",
    L"or",
    L"org",
    L"pop",
    L"proc",
    L"proto",
    L"ptr",
    L"public",
    L"push",
    L"qword",
    L"r10",
    L"r11",
    L"r12",
    L"r13",
    L"r14",
    L"r15",
    L"r8",
    L"r9",
    L"rax",
    L"rbp",
    L"rbx",
    L"rcx",
    L"rdi",
    L"rdx",
    L"rep",
    L"repe",
    L"repne",
    L"resb",
    L"resd",
    L"resq",
    L"resw",
    L"ret",
    L"rip",
    L"rol",
    L"ror",
    L"rsi",
    L"rsp",
    L"sahf",
    L"sal",
    L"sar",
    L"sbb",
    L"scasb",
    L"scasw",
    L"section",
    L"segment",
    L"seta",
    L"setb",
    L"sete",
    L"setg",
    L"setl",
    L"setne",
    L"setz",
    L"shl",
    L"shr",
    L"stosb",
    L"stosw",
    L"strict",
    L"sub",
    L"tbyte",
    L"test",
    L"times",
    L"word",
    L"xadd",
    L"xchg",
    L"xor"
};
static const WCHAR* const kKwCSharp[] = {
    L"abstract",L"as",L"async",L"await",L"base",L"bool",L"break",L"byte",L"case",L"catch",
    L"char",L"checked",L"class",L"const",L"continue",L"decimal",L"default",L"delegate",L"do",
    L"double",L"dynamic",L"else",L"enum",L"event",L"explicit",L"extern",L"false",L"finally",
    L"fixed",L"float",L"for",L"foreach",L"get",L"goto",L"if",L"implicit",L"in",L"init",L"int",
    L"interface",L"internal",L"is",L"lock",L"long",L"namespace",L"new",L"not",L"null",
    L"object",L"operator",L"or",L"out",L"override",L"params",L"partial",L"private",
    L"protected",L"public",L"readonly",L"record",L"ref",L"return",L"sbyte",L"sealed",L"set",
    L"short",L"sizeof",L"stackalloc",L"static",L"string",L"struct",L"switch",L"this",L"throw",
    L"true",L"try",L"typeof",L"uint",L"ulong",L"unchecked",L"unsafe",L"ushort",L"using",
    L"value",L"var",L"virtual",L"void",L"volatile",L"when",L"where",L"while",L"with",L"yield"
};
static const WCHAR* const kKwPhp[] = {
    L"abstract",L"and",L"array",L"as",L"break",L"callable",L"case",L"catch",L"class",L"clone",
    L"const",L"continue",L"declare",L"default",L"die",L"do",L"echo",L"else",L"elseif",
    L"empty",L"enddeclare",L"endfor",L"endforeach",L"endif",L"endswitch",L"endwhile",L"enum",
    L"eval",L"exit",L"extends",L"false",L"final",L"finally",L"fn",L"for",L"foreach",
    L"function",L"global",L"goto",L"if",L"implements",L"include",L"include_once",
    L"instanceof",L"insteadof",L"interface",L"isset",L"list",L"match",L"namespace",L"new",
    L"null",L"or",L"print",L"private",L"protected",L"public",L"readonly",L"require",
    L"require_once",L"return",L"static",L"switch",L"throw",L"trait",L"true",L"try",L"unset",
    L"use",L"var",L"while",L"xor",L"yield"
};
static const WCHAR* const kKwSql[] = {
    L"add",L"all",L"alter",L"and",L"any",L"as",L"asc",L"authorization",L"avg",L"begin",
    L"between",L"bigint",L"binary",L"bit",L"blob",L"boolean",L"by",L"cascade",L"case",
    L"char",L"character",L"check",L"close",L"collate",L"column",L"commit",L"constraint",
    L"count",L"create",L"cross",L"current_date",L"current_time",L"current_timestamp",
    L"cursor",L"database",L"date",L"datetime",L"day",L"deallocate",L"decimal",L"declare",
    L"default",L"delete",L"desc",L"distinct",L"double",L"drop",L"else",L"end",L"escape",
    L"except",L"exec",L"execute",L"exists",L"fetch",L"float",L"foreign",L"from",L"full",
    L"grant",L"group",L"having",L"hour",L"in",L"index",L"inner",L"insert",L"int",L"integer",
    L"intersect",L"interval",L"into",L"is",L"join",L"key",L"left",L"like",L"limit",L"max",
    L"min",L"minute",L"month",L"natural",L"no",L"not",L"null",L"numeric",L"offset",L"on",
    L"open",L"or",L"order",L"outer",L"primary",L"procedure",L"references",L"release",
    L"right",L"rollback",L"rowcount",L"savepoint",L"schema",L"select",L"set",L"sum",L"table",
    L"temp",L"temporary",L"text",L"then",L"time",L"timestamp",L"to",L"top",L"transaction",
    L"trigger",L"truncate",L"union",L"unique",L"update",L"values",L"varchar",L"view",L"when",
    L"where",L"with",L"year"
};
static const WCHAR* const kKwPython[] = {
    L"False", L"None", L"True", L"and", L"as",
    L"assert", L"async", L"await", L"break", L"class",
    L"continue", L"def", L"del", L"elif", L"else",
    L"except", L"finally", L"for", L"from", L"global",
    L"if", L"import", L"in", L"is", L"lambda",
    L"match", L"nonlocal", L"not", L"or", L"pass",
    L"raise", L"return", L"try", L"type", L"while",
    L"with", L"yield"
};
static const WCHAR* const kKwJs[] = {
    L"as",L"async",L"await",L"break",L"case",L"catch",L"class",L"const",L"continue",
    L"debugger",L"declare",L"default",L"delete",L"do",L"else",L"enum",L"export",L"extends",
    L"false",L"finally",L"for",L"from",L"function",L"get",L"if",L"implements",L"import",
    L"in",L"instanceof",L"interface",L"keyof",L"let",L"module",L"namespace",L"new",L"null",
    L"number",L"object",L"of",L"private",L"protected",L"public",L"readonly",L"return",
    L"satisfies",L"set",L"static",L"super",L"switch",L"symbol",L"this",L"throw",L"true",
    L"try",L"type",L"typeof",L"undefined",L"unique",L"unknown",L"var",L"void",L"while",
    L"with",L"yield"
};
static const WCHAR* const kKwJava[] = {
    L"abstract",L"assert",L"boolean",L"break",L"byte",L"case",L"catch",L"char",L"class",L"const",
    L"continue",L"default",L"do",L"double",L"else",L"enum",L"extends",L"false",L"final",L"finally",
    L"float",L"for",L"goto",L"if",L"implements",L"import",L"instanceof",L"int",L"interface",L"long",
    L"native",L"new",L"non-sealed",L"null",L"object",L"package",L"permits",L"private",
    L"protected",L"public",L"record",L"return",L"sealed",L"short",L"static",L"strictfp",
    L"super",L"switch",L"synchronized",L"this",L"throw",L"throws",L"transient",L"true",L"try",
    L"var",L"void",L"volatile",L"while",L"with",L"yield"
};
static const WCHAR* const kKwGo[] = {
    L"break",L"case",L"chan",L"const",L"continue",L"default",L"defer",L"else",L"fallthrough",L"false",
    L"for",L"func",L"go",L"goto",L"if",L"import",L"interface",L"iota",L"map",L"nil",
    L"package",L"range",L"return",L"select",L"struct",L"switch",L"true",L"type",L"var"
};
static const WCHAR* const kKwRust[] = {
    L"Self", L"as", L"async", L"await", L"become",
    L"box", L"break", L"const", L"continue", L"crate",
    L"dyn", L"else", L"enum", L"extern", L"false",
    L"final", L"fn", L"for", L"gen", L"if",
    L"impl", L"in", L"let", L"loop", L"macro",
    L"match", L"mod", L"move", L"mut", L"override",
    L"priv", L"pub", L"raw", L"ref", L"return",
    L"self", L"static", L"struct", L"super", L"trait",
    L"true", L"try", L"type", L"typeof", L"union",
    L"unsafe", L"unsized", L"use", L"virtual", L"where",
    L"while", L"yield"
};
static const WCHAR* const kKwRuby[] = {
    L"BEGIN", L"END", L"alias", L"and", L"begin",
    L"break", L"case", L"class", L"def", L"defined?",
    L"do", L"else", L"elsif", L"end", L"ensure",
    L"false", L"for", L"if", L"in", L"module",
    L"next", L"nil", L"not", L"or", L"redo",
    L"rescue", L"retry", L"return", L"self", L"super",
    L"then", L"true", L"undef", L"unless", L"until",
    L"when", L"while", L"yield"
};
static const WCHAR* const kKwLog[] = {
    L"ALERT",
    L"CRIT",
    L"CRITICAL",
    L"DBG",
    L"DEBUG",
    L"EMERG",
    L"EMERGENCY",
    L"ERR",
    L"ERROR",
    L"FAIL",
    L"FAILED",
    L"FAILURE",
    L"FATAL",
    L"INFO",
    L"NOTICE",
    L"OK",
    L"SEVERE",
    L"SUCCESS",
    L"TRACE",
    L"VERBOSE",
    L"WARN",
    L"WARNING"
};
static const WCHAR* const kKwIni[] = {
    L"false",L"no",L"off",L"on",L"true",L"yes"
};
static const WCHAR* const kKwMarkdown[] = {
    L"false",L"null",L"true"
};
static const WCHAR* const kKwPowershell[] = {
    L"$false",
    L"$null",
    L"$true",
    L"begin",
    L"break",
    L"catch",
    L"class",
    L"continue",
    L"data",
    L"default",
    L"define",
    L"do",
    L"dynamicparam",
    L"else",
    L"elseif",
    L"end",
    L"enum",
    L"exit",
    L"filter",
    L"finally",
    L"for",
    L"foreach",
    L"forever",
    L"from",
    L"function",
    L"hidden",
    L"if",
    L"in",
    L"param",
    L"process",
    L"return",
    L"static",
    L"switch",
    L"throw",
    L"trap",
    L"try",
    L"until",
    L"using",
    L"var",
    L"while",
    L"workflow"
};
static const WCHAR* const kKwShell[] = {
    L"alias",
    L"break",
    L"case",
    L"continue",
    L"do",
    L"done",
    L"elif",
    L"else",
    L"esac",
    L"export",
    L"fi",
    L"for",
    L"function",
    L"if",
    L"in",
    L"local",
    L"readonly",
    L"return",
    L"select",
    L"set",
    L"shift",
    L"source",
    L"then",
    L"time",
    L"trap",
    L"unset",
    L"until",
    L"while"
};
static const WCHAR* const kKwBasic[] = {
    L"ADDHANDLER",
    L"AND",
    L"AS",
    L"ASYNC",
    L"AWAIT",
    L"BOOLEAN",
    L"BYREF",
    L"BYTE",
    L"BYVAL",
    L"CALL",
    L"CASE",
    L"CATCH",
    L"CBOOL",
    L"CBYTE",
    L"CDBL",
    L"CINT",
    L"CLASS",
    L"CLNG",
    L"CLOSE",
    L"CONST",
    L"CONTINUE",
    L"CSNG",
    L"CSTR",
    L"CTYPE",
    L"CURRENCY",
    L"DATE",
    L"DECLARE",
    L"DIM",
    L"DIRECTCAST",
    L"DO",
    L"DOUBLE",
    L"EACH",
    L"ELSE",
    L"ELSEIF",
    L"END",
    L"ENUM",
    L"ERROR",
    L"EXIT",
    L"FALSE",
    L"FINALLY",
    L"FOR",
    L"FUNCTION",
    L"GET",
    L"GETTYPE",
    L"GOSUB",
    L"GOTO",
    L"HANDLES",
    L"IF",
    L"IMPORTS",
    L"IN",
    L"INPUT",
    L"INTEGER",
    L"IS",
    L"LET",
    L"LIBRARY",
    L"LONG",
    L"LOOP",
    L"ME",
    L"MOD",
    L"MODULE",
    L"MYBASE",
    L"MYCLASS",
    L"NAMESPACE",
    L"NARROWING",
    L"NEW",
    L"NEXT",
    L"NOT",
    L"NOTHING",
    L"OBJECT",
    L"OF",
    L"ON",
    L"OPEN",
    L"OPERATOR",
    L"OPTION",
    L"OR",
    L"OVERLOADS",
    L"OVERRIDES",
    L"PRESERVE",
    L"PRINT",
    L"PRIVATE",
    L"PUBLIC",
    L"RAISEEVENT",
    L"REDIM",
    L"REM",
    L"REMOVEHANDLER",
    L"RESUME",
    L"RETURN",
    L"SELECT",
    L"SET",
    L"SHADOWS",
    L"SHARED",
    L"SINGLE",
    L"STATIC",
    L"STEP",
    L"STOP",
    L"STRING",
    L"SUB",
    L"THEN",
    L"THROW",
    L"TO",
    L"TRUE",
    L"TRY",
    L"TRYCAST",
    L"TYPE",
    L"TYPEOF",
    L"UNTIL",
    L"USING",
    L"VARIANT",
    L"WEND",
    L"WHILE",
    L"WIDENING",
    L"WITH",
    L"WITHEVENTS",
    L"XOR"
};
static const WCHAR* const kKwJson[] = {
    L"false",L"null",L"true"
};
static const WCHAR* const kKwSwift[] = {
    L"Any", L"Self", L"actor", L"as", L"associatedtype",
    L"async", L"await", L"break", L"case", L"catch",
    L"class", L"continue", L"convenience", L"default", L"defer",
    L"deinit", L"didSet", L"do", L"else", L"enum",
    L"extension", L"fallthrough", L"false", L"fileprivate", L"final",
    L"for", L"func", L"guard", L"if", L"import",
    L"in", L"infix", L"init", L"inout", L"internal",
    L"is", L"lazy", L"left", L"let", L"mutating",
    L"nil", L"none", L"nonisolated", L"open", L"operator",
    L"optional", L"override", L"postfix", L"precedencegroup", L"prefix",
    L"private", L"protocol", L"public", L"repeat", L"required",
    L"rethrows", L"return", L"right", L"self", L"some",
    L"static", L"struct", L"subscript", L"super", L"switch",
    L"throw", L"throws", L"true", L"try", L"typealias",
    L"unowned", L"var", L"weak", L"where", L"while",
    L"willSet"
};
static const WCHAR* const kKwKotlin[] = {
    L"abstract",L"actual",L"annotation",L"as",L"break",L"by",L"catch",L"class",L"companion",L"const",
    L"constructor",L"continue",L"crossinline",L"data",L"delegate",L"do",L"dynamic",L"else",L"enum",L"expect",
    L"external",L"false",L"field",L"file",L"final",L"finally",L"for",L"fun",L"get",L"if",
    L"import",L"in",L"infix",L"init",L"inline",L"inner",L"interface",L"internal",L"is",L"lateinit",
    L"noinline",L"null",L"object",L"open",L"operator",L"out",L"override",L"package",L"param",L"private",
    L"property",L"protected",L"public",L"receiver",L"reified",L"return",L"sealed",L"set",L"setparam",L"super",
    L"suspend",L"tailrec",L"this",L"throw",L"true",L"try",L"typealias",L"typeof",L"val",
    L"value",L"var",L"vararg",L"when",L"where",L"while"
};

/* Additional compact keyword sets for common data/configuration languages. */
static const WCHAR* const kKwCss[] = {
    L"align-content",L"align-items",L"align-self",L"animation",L"background",L"border",
    L"bottom",L"box-shadow",L"box-sizing",L"color",L"content",L"cursor",L"display",
    L"filter",L"flex",L"flex-basis",L"flex-direction",L"flex-grow",L"flex-shrink",
    L"float",L"font",L"font-family",L"font-size",L"font-style",L"font-weight",
    L"gap",L"grid",L"grid-area",L"grid-template-columns",L"height",L"justify-content",
    L"left",L"letter-spacing",L"line-height",L"margin",L"max-height",L"max-width",
    L"min-height",L"min-width",L"opacity",L"order",L"overflow",L"padding",L"position",
    L"right",L"text-align",L"text-decoration",L"text-overflow",L"top",L"transform",
    L"transition",L"vertical-align",L"visibility",L"white-space",L"width",L"z-index"
};
static const WCHAR* const kKwYaml[] = {
    L"false",L"no",L"null",L"off",L"on",L"true",L"yes"
};
static const WCHAR* const kKwLua[] = {
    L"and",L"break",L"do",L"else",L"elseif",L"end",L"false",L"for",L"function",
    L"goto",L"if",L"in",L"local",L"nil",L"not",L"or",L"repeat",L"return",
    L"then",L"true",L"until",L"while"
};
static const WCHAR* const kKwPerl[] = {
    L"BEGIN",L"END",L"and",L"cmp",L"continue",L"default",L"do",L"else",L"elsif",
    L"eq",L"for",L"foreach",L"ge",L"given",L"goto",L"gt",L"if",L"le",L"local",
    L"lt",L"my",L"ne",L"no",L"not",L"or",L"our",L"package",L"require",L"return",
    L"state",L"sub",L"unless",L"until",L"use",L"when",L"while",L"xor"
};

/* ---------- language descriptors ---------- */

#define NKW(t) ((int)(sizeof(t) / sizeof(t[0])))

/* run kinds: 0 = code, 1 = keyword/tag, 2 = string, 3 = comment, 4 = number */
struct CodeLang {
    const WCHAR* const* kw; int kwN; BOOL fold;
    const WCHAR* lc1;  int lc1N;   /* line comment token 1 (// # ; -- ') */
    const WCHAR* lc2;  int lc2N;   /* line comment token 2 */
    const WCHAR* bs;   int bsN;    /* block comment opener: slash, <!--, brace, paren, <# */
    const WCHAR* be;   int beN;    /* block comment closer */
    BOOL esc;                      /* backslash escapes inside strings */
    BYTE mode;                     /* 0 = plain, 1 = ini, 2 = html, 3 = markdown, 4 = json */
    BOOL dollar;                   /* $identifier is a keyword (PS/shell) */
    BOOL preproc;                  /* # directive at the start of a C-family line */
};
/* SL = slash-block languages (same set as 4More) */
static const CodeLang g_cpp   = { kKwCpp,   NKW(kKwCpp), FALSE, L"//", 2, nullptr,0, L"/*",2, L"*/",2, TRUE,  0, FALSE, TRUE };
static const CodeLang g_csh   = { kKwCSharp,NKW(kKwCSharp), FALSE, L"//", 2, nullptr,0, L"/*",2, L"*/",2, TRUE,  0, FALSE, TRUE };
static const CodeLang g_java  = { kKwJava,  NKW(kKwJava), FALSE, L"//", 2, nullptr,0, L"/*",2, L"*/",2, TRUE,  0, FALSE, FALSE };
static const CodeLang g_js    = { kKwJs,    NKW(kKwJs), FALSE, L"//", 2, nullptr,0, L"/*",2, L"*/",2, TRUE,  0, FALSE, FALSE };
static const CodeLang g_go    = { kKwGo,    NKW(kKwGo), FALSE, L"//", 2, nullptr,0, L"/*",2, L"*/",2, TRUE,  0, FALSE, FALSE };
static const CodeLang g_rust  = { kKwRust,  NKW(kKwRust), FALSE, L"//", 2, nullptr,0, L"/*",2, L"*/",2, TRUE,  0, FALSE, FALSE };
static const CodeLang g_swift = { kKwSwift, NKW(kKwSwift), FALSE, L"//", 2, nullptr,0, L"/*",2, L"*/",2, TRUE,  0, FALSE, FALSE };
static const CodeLang g_kot   = { kKwKotlin,NKW(kKwKotlin), FALSE, L"//", 2, nullptr,0, L"/*",2, L"*/",2, TRUE,  0, FALSE, FALSE };
static const CodeLang g_sql   = { kKwSql,   NKW(kKwSql), TRUE,  L"--", 2, nullptr,0, L"/*",2, L"*/",2, FALSE, 0, FALSE, FALSE };
static const CodeLang g_php   = { kKwPhp,   NKW(kKwPhp), FALSE, L"//", 2, L"#",   1, L"/*",2, L"*/",2, TRUE,  0, FALSE, FALSE };
static const CodeLang g_asm   = { kKwAsm,   NKW(kKwAsm), TRUE,  L";",  1, nullptr,0, nullptr,0, nullptr,0, FALSE, 0, FALSE, FALSE };
static const CodeLang g_basic = { kKwBasic, NKW(kKwBasic), TRUE,  L"'",  1, nullptr,0, nullptr,0, nullptr,0, FALSE, 0, FALSE, FALSE };
static const CodeLang g_pas   = { kKwPascal,NKW(kKwPascal), TRUE,  L"//", 2, nullptr,0, L"{",  1, L"}",  1, FALSE, 0, FALSE, FALSE };
static const CodeLang g_html  = { nullptr,    0, FALSE, nullptr,0, nullptr,0, L"<!--",4, L"-->",3, FALSE, 2, FALSE, FALSE };
static const CodeLang g_ini   = { kKwIni,   NKW(kKwIni), TRUE,  L";",  1, L"#",   1, nullptr,0, nullptr,0, FALSE, 1, FALSE, FALSE };
static const CodeLang g_log   = { kKwLog,   NKW(kKwLog), TRUE,  nullptr,0, nullptr,0, nullptr,0, nullptr,0, FALSE, 0, FALSE, FALSE };
static const CodeLang g_md    = { kKwMarkdown,NKW(kKwMarkdown), TRUE, nullptr,0, nullptr,0, nullptr,0, nullptr,0, FALSE, 3, FALSE, FALSE };
static const CodeLang g_json  = { kKwJson,  NKW(kKwJson), FALSE, nullptr,0, nullptr,0, nullptr,0, nullptr,0, FALSE, 4, FALSE, FALSE };
static const CodeLang g_jsonc = { kKwJson,  NKW(kKwJson), FALSE, L"//",2, nullptr,0, L"/*",2, L"*/",2, TRUE, 4, FALSE, FALSE };
static const CodeLang g_ps    = { kKwPowershell,NKW(kKwPowershell), FALSE, L"#", 1, nullptr,0, L"<#",2, L"#>",2, FALSE, 0, TRUE, FALSE };
static const CodeLang g_py    = { kKwPython, NKW(kKwPython), FALSE, L"#",  1, nullptr,0, nullptr,0, nullptr,0, FALSE, 0, FALSE, FALSE };
static const CodeLang g_ruby  = { kKwRuby,  NKW(kKwRuby), FALSE, L"#",  1, nullptr,0, nullptr,0, nullptr,0, FALSE, 0, FALSE, FALSE };
static const CodeLang g_sh    = { kKwShell, NKW(kKwShell), TRUE,  L"#",  1, nullptr,0, nullptr,0, nullptr,0, FALSE, 0, TRUE, FALSE };
static const CodeLang g_css   = { kKwCss,   NKW(kKwCss), TRUE,  nullptr,0, nullptr,0, L"/*",2, L"*/",2, TRUE,  7, FALSE, FALSE };
static const CodeLang g_yaml  = { kKwYaml,  NKW(kKwYaml), FALSE, L"#",1, nullptr,0, nullptr,0, nullptr,0, TRUE,  5, FALSE, FALSE };
static const CodeLang g_toml  = { kKwIni,   NKW(kKwIni), TRUE,  L"#",1, nullptr,0, nullptr,0, nullptr,0, TRUE,  1, FALSE, FALSE };
static const CodeLang g_lua   = { kKwLua,   NKW(kKwLua), FALSE, L"--",2, nullptr,0, L"--[[",4, L"]]",2, TRUE,  0, FALSE, FALSE };
static const CodeLang g_perl  = { kKwPerl,  NKW(kKwPerl), FALSE, L"#",1, nullptr,0, nullptr,0, nullptr,0, TRUE,  0, TRUE, FALSE };
static const CodeLang g_diff  = { nullptr, 0, FALSE, nullptr,0, nullptr,0, nullptr,0, nullptr,0, FALSE, 6, FALSE, FALSE };
static const CodeLang g_plain = { nullptr,   0, FALSE, nullptr,0, nullptr,0, nullptr,0, nullptr,0, FALSE, 0, FALSE, FALSE };

/* Extension list -> language, in the same order the if-chain had (the first
   list that carries the extension wins). Drives the bucket index below. */
static const struct { const WCHAR* list; const CodeLang* lang; } g_langExts[] = {
    { L"c,h,cpp,cxx,cc,hpp,hxx,hh,ipp,inl,tpp,ixx,mm,m,cu,cuh,hlsl,hlsli,glsl,vert,frag,geom,tesc,tese,comp", &g_cpp },
    { L"cs", &g_csh },
    { L"js,mjs,cjs,ts,tsx,jsx,mts,cts", &g_js },
    { L"py,pyw,pyi,pyx,pxd", &g_py },
    { L"json,geojson,jsonl,ndjson,ipynb,webmanifest,har,topojson", &g_json },
    { L"jsonc,json5", &g_jsonc },
    { L"md,markdown,mdown,mkd,mkdn,mdx,rst,adoc,org,textile", &g_md },
    { L"log,out,err,trace,stacktrace", &g_log },
    { L"ini,inf,cfg,conf,properties,editorconfig,desktop,theme,npmrc", &g_ini },
    { L"toml", &g_toml },
    { L"yaml,yml", &g_yaml },
    { L"ps1,ps1xml,psd1,psm1", &g_ps },
    { L"sh,bash,zsh,ksh,fish,bat,cmd", &g_sh },
    { L"java", &g_java },
    { L"go", &g_go },
    { L"rs", &g_rust },
    { L"rb", &g_ruby },
    { L"php,phtml", &g_php },
    { L"pl,pm,t,perl", &g_perl },
    { L"lua", &g_lua },
    { L"sql", &g_sql },
    { L"kt,kts", &g_kot },
    { L"swift", &g_swift },
    { L"pas,pp,dpr,lpr", &g_pas },
    { L"bas,vb,vbs,frm,cls,bi", &g_basic },
    { L"asm,s,inc", &g_asm },
    { L"css,scss,sass,less", &g_css },
    { L"diff,patch", &g_diff },
    { L"html,htm,xhtml,xml,xsl,xslt,xsd,dtd,svg,xaml,axaml,fxml,csproj,"
      L"vbproj,fsproj,vcxproj,props,targets,resx,plist,storyboard,xib,"
      L"wsdl,rss,atom,rdf,nuspec,config,iml,gpx,kml,musicxml,opf,ncx,"
      L"ui,glade,policy,manifest,vue,svelte,astro", &g_html },
};

/* First-letter bucket over every item of every language list: CodeLangForPath
   scanned up to 29 comma lists per text open (a full walk for unknown
   extensions, which are the majority of plain-text files). Items carry their
   list index; the lookup returns the LOWEST matching list, exactly what the
   chain answered. Built once (thread-safe static). */
struct LangExtIdx {
    unsigned short begin[27] = {}, count[27] = {};
    std::vector<std::wstring> item;       /* folded item text */
    std::vector<unsigned short> itemLang; /* list index per item, bucket order */
    LangExtIdx()
    {
        struct Tmp { unsigned short b; unsigned short lang; std::wstring t; };
        std::vector<Tmp> all;
        for (unsigned short li = 0; li < (unsigned short)_countof(g_langExts); ++li) {
            const WCHAR* p = g_langExts[li].list;
            while (*p) {
                const WCHAR* q = p;
                while (*q && *q != L',') ++q;
                std::wstring t;
                for (const WCHAR* r = p; r < q; ++r) t += FoldCh(*r);
                all.push_back({ (unsigned short)ExtBucket(p[0]), li, std::move(t) });
                p = *q ? q + 1 : q;
            }
        }
        unsigned short at[27] = {};
        for (const Tmp& t : all) ++at[t.b];
        unsigned short run = 0;
        for (unsigned b = 0; b < 27; ++b) { begin[b] = run; count[b] = at[b]; run = (unsigned short)(run + at[b]); }
        item.resize(all.size());
        itemLang.resize(all.size());
        unsigned short cur[27] = {};
        for (const Tmp& t : all) {
            const unsigned short k = (unsigned short)(begin[t.b] + cur[t.b]++);
            item[k] = std::move(t.t);
            itemLang[k] = t.lang;
        }
    }
    /* lowest list index carrying `fold` (already case-folded), or -1 */
    int Find(const WCHAR* fold) const
    {
        int best = -1;
        const unsigned b = ExtBucket(fold[0]);
        const unsigned short stop = (unsigned short)(begin[b] + count[b]);
        for (unsigned short k = begin[b]; k < stop; ++k)
            if ((int)itemLang[k] < best || best < 0) {
                if (item[k].size() == wcslen(fold) && !item[k].compare(fold))
                    best = itemLang[k];
            }
        return best;
    }
};

const CodeLang* CodeLangForPath(const WCHAR* path)
{
    if (!path || !path[0]) return &g_plain;
    const WCHAR* file = PathFindFileNameW(path);
    if (file && (!_wcsicmp(file, L"Dockerfile") || !_wcsicmp(file, L"Containerfile"))) return &g_sh;
    if (file && (!_wcsicmp(file, L"Makefile") || !_wcsicmp(file, L"GNUmakefile"))) return &g_sh;
    if (file && (!_wcsicmp(file, L"CMakeLists.txt"))) return &g_sh;
    const WCHAR* e = PathFindExtensionW(path);
    if (!e || !e[0]) return &g_plain;
    ++e;
    static const LangExtIdx idx; /* built once, thread-safe */
    /* same 15-char fold the old ExtIs applied to the candidate */
    WCHAR fold[16];
    int n = 0;
    while (e[n] && n < 15) { fold[n] = FoldCh(e[n]); ++n; }
    fold[n] = 0;
    const int hit = idx.Find(fold);
    return hit >= 0 ? g_langExts[hit].lang : &g_plain;
}

/* ---------- keyword lookup (sorted tables → binary search) ---------- */

/* FoldCh (ASCII case fold) lives in 4Peek.h — shared with the Ctrl+F scan. */

/* Case-aware strcmp for sorted keyword tables (fold tables compared folded). */
static int CodeKwCmp(const WCHAR* p, int n, const WCHAR* kw, BOOL fold)
{
    int i = 0;
    for (; i < n && kw[i]; ++i) {
        WCHAR a = fold ? FoldCh(p[i]) : p[i];
        WCHAR b = fold ? FoldCh(kw[i]) : kw[i];
        if (a != b) return a < b ? -1 : 1;
    }
    if (i == n && kw[i] == 0) return 0;
    if (i == n) return -1; /* p is prefix of kw */
    return 1;              /* kw is prefix of p */
}

static BOOL CodeIsKeyword(const CodeLang* L, const WCHAR* p, int n)
{
    if (!L->kw || n <= 0 || n > 40) return FALSE;
    /* Fast reject on first character against the sorted table ends — most
       identifiers are not keywords and the tables only cover a letter span.
       Cuts the common miss path before any binary-search step. */
    const WCHAR p0 = L->fold ? FoldCh(p[0]) : p[0];
    const WCHAR lo0 = L->fold ? FoldCh(L->kw[0][0]) : L->kw[0][0];
    const WCHAR hi0 = L->fold ? FoldCh(L->kw[L->kwN - 1][0]) : L->kw[L->kwN - 1][0];
    if (p0 < lo0 || p0 > hi0) return FALSE;
    /* Binary search — tables are sorted; fold tables compared case-insensitively */
    int lo = 0, hi = L->kwN - 1;
    while (lo <= hi) {
        const int mid = lo + ((hi - lo) >> 1);
        const int cmp = CodeKwCmp(p, n, L->kw[mid], L->fold);
        if (cmp == 0) return TRUE;
        if (cmp < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return FALSE;
}

/* ---------- tokenizer ----------
 * Slice-based: runs for one visible slice with carried state.
 * State: 0 = code, 1 = string, 2 = block comment, 3 = continued preprocessor,
 *        4 = HTML/XML tag body, 5 = quoted attribute value.
 * Run kinds: 0 code, 1 keyword/tag, 2 string, 3 comment, 4 number,
 *            5 preprocessor/diff hunk, 6 added diff line, 7 removed diff line. */

static BOOL IsIdentStart(WCHAR c)
{
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z')
        || c == L'_' || c == L'$' || c == L'@';
}
static BOOL IsIdentCh(WCHAR c)
{
    return IsIdentStart(c) || (c >= L'0' && c <= L'9') || c == L'?';
}
static BOOL IsDigit(WCHAR c) { return c >= L'0' && c <= L'9'; }
static BOOL IsHex(WCHAR c)
{
    return IsDigit(c) || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
}

static BOOL HasStrings(const CodeLang* L)
{
    return L != &g_plain && L != &g_log && L != &g_md; /* apostrophes are prose there */
}

/* Same condition CodeStateAfterLine uses to skip the character walk: when it
   answers FALSE, every slice of a line carries the line-start state. */
BOOL CodeCarriesState(const CodeLang* L)
{
    return L && (L->bsN || L->preproc || L->mode == 2 || L->mode == 3 || HasStrings(L));
}

static BOOL IsPreprocessorLine(const WCHAR* s, int len)
{
    int i = 0;
    while (i < len && (s[i] == L' ' || s[i] == L'\t')) ++i;
    return i < len && s[i] == L'#';
}

static BOOL PreprocessorContinues(const WCHAR* s, int len)
{
    while (len > 0 && (s[len - 1] == L' ' || s[len - 1] == L'\t' || s[len - 1] == L'\r')) --len;
    if (!len || s[len - 1] != L'\\') return FALSE;
    int slashes = 0;
    while (len > 0 && s[len - 1] == L'\\') { --len; ++slashes; }
    return (slashes & 1) != 0;
}

/* Markdown fenced blocks are carried across lines so code samples are not
   mistaken for prose (the renderer deliberately leaves their code unparsed). */
static BOOL MarkdownFenceLine(const WCHAR* s, int len, BOOL closing)
{
    int i = 0;
    while (i < len && (s[i] == L' ' || s[i] == L'\t')) ++i;
    if (i + 2 >= len || (s[i] != L'`' && s[i] != L'~')) return FALSE;
    const WCHAR marker = s[i];
    int j = i;
    while (j < len && s[j] == marker) ++j;
    if (j - i < 3) return FALSE;
    if (!closing) return TRUE;
    while (j < len && (s[j] == L' ' || s[j] == L'\t' || s[j] == L'\r')) ++j;
    return j == len;
}

/* state after one line — carried to the next (strings/block comments) */
BYTE CodeStateAfterLine(const CodeLang* L, const WCHAR* s, int len, BYTE in)
{
    if (!L || !s) return 0;
    if (len <= 0) {
        if (L->mode == 3) return in == 6 ? 6 : 0; /* blank line inside a Markdown fence */
        if (L->preproc && in == 3) return 0;       /* empty line ends a continued directive */
        return in == 1 ? 0 : in;                  /* preserve block comments / XML tags */
    }
    if (L->mode == 6) return 0; /* diff runs are line-local */
    /* no block comments, strings, tags, fences or directives: nothing can carry
       to the next line, so plain text and logs skip the character walk */
    if (in == 0 && !L->bsN && !L->preproc && L->mode != 2 && L->mode != 3 && !HasStrings(L))
        return 0;
    if (L->mode == 3) {
        if (in == 6) return MarkdownFenceLine(s, len, TRUE) ? 0 : 6;
        if (MarkdownFenceLine(s, len, FALSE)) return 6;
    }
    if (L->preproc && (in == 3 || (in == 0 && IsPreprocessorLine(s, len))))
        return PreprocessorContinues(s, len) ? 3 : 0;

    const BOOL strings = HasStrings(L);
    const WCHAR bs0 = L->bsN ? L->bs[0] : 0;
    const WCHAR lc1 = L->lc1N ? L->lc1[0] : 0, lc2 = L->lc2N ? L->lc2[0] : 0;
    int i = 0;
    while (i < len) {
        WCHAR c = s[i];
        if (in == 2) {
            if (L->beN && i + L->beN <= len && !wmemcmp(s + i, L->be, L->beN)) { i += L->beN; in = 0; }
            else ++i;
            continue;
        }
        if (in == 1) {
            if (c == L'\\' && L->esc) { i += 2; continue; }
            if (c == L'"' || c == L'\'' || c == L'`') in = 0;
            ++i;
            continue;
        }
        if (in == 4) { /* inside an HTML/XML opening tag */
            if (c == L'"' || c == L'\'') { in = 5; ++i; continue; }
            if (c == L'>') in = 0;
            ++i;
            continue;
        }
        if (in == 5) { /* quoted HTML/XML attribute value */
            if (c == L'"' || c == L'\'') in = 4;
            ++i;
            continue;
        }
        /* Check block openers first: Lua's --[[ also begins with its -- line comment. */
        /* first-character test before the call: it rejects almost every position */
        if (c == bs0 && L->bsN && i + L->bsN <= len && !wmemcmp(s + i, L->bs, L->bsN)) { i += L->bsN; in = 2; continue; }
        if (c == lc1 && L->lc1N && i + L->lc1N <= len && !wmemcmp(s + i, L->lc1, L->lc1N)) return 0;
        if (c == lc2 && L->lc2N && i + L->lc2N <= len && !wmemcmp(s + i, L->lc2, L->lc2N)) return 0;
        if (L->mode == 2 && c == L'<') {
            int j = i + 1;
            if (j < len && (s[j] == L'/' || s[j] == L'!' || s[j] == L'?')) ++j;
            while (j < len && (IsIdentCh(s[j]) || s[j] == L':' || s[j] == L'-')) ++j;
            if (j > i + 1) { i = j; in = 4; continue; }
        }
        if (strings && (c == L'"' || c == L'\'' || c == L'`')) { in = 1; ++i; continue; }
        ++i;
    }
    return in == 1 ? 0 : in;
}

int CodeRuns(const CodeLang* L, const WCHAR* s, int len, BYTE* pstate, CodeRun* out, int maxOut)
{
    BYTE st = *pstate;
    int n = 0, runA = 0;
    BYTE cur = 0;
    auto flush = [&](int i) {
        if (i > runA && n < maxOut) {
            out[n].start = runA;
            out[n].len = i - runA;
            out[n].kind = cur;
            ++n;
        }
    };
    auto setk = [&](int i, BYTE k) {
        if (k != cur) { flush(i); runA = i; cur = k; }
    };

    /* C-family directives and their backslash-continued lines are one token. */
    if (L->preproc && (st == 3 || (st == 0 && IsPreprocessorLine(s, len)))) {
        setk(0, 5);
        flush(len);
        *pstate = PreprocessorContinues(s, len) ? 3 : 0;
        return n;
    }
    if (L->mode == 6) {
        BYTE kind = 0;
        if (len >= 1 && s[0] == L'+') kind = 6;
        else if (len >= 1 && s[0] == L'-') kind = 7;
        else if (len >= 2 && s[0] == L'@' && s[1] == L'@') kind = 5;
        else if (len >= 2 && s[0] == L'=' && s[1] == L'=') kind = 5;
        if (kind) setk(0, kind);
        flush(len);
        *pstate = 0;
        return n;
    }
    if (L->mode == 3) {
        if ((st == 0 && MarkdownFenceLine(s, len, FALSE)) ||
            (st == 6 && MarkdownFenceLine(s, len, TRUE))) {
            setk(0, 5);
            flush(len);
            *pstate = st == 6 ? 0 : 6;
            return n;
        }
        if (st == 6) {
            flush(len); /* opaque fenced code line */
            *pstate = 6;
            return n;
        }
    }

    int i = 0;
    while (i < len) {
        WCHAR c = s[i];

        if (st == 4) { /* HTML/XML tag body: attribute names and values */
            if (c == L'>') { setk(i + 1, 1); ++i; st = 0; continue; }
            if (c == L'"' || c == L'\'') { setk(i, 2); ++i; st = 5; continue; }
            if (IsIdentStart(c)) {
                int a = i++;
                while (i < len && (IsIdentCh(s[i]) || s[i] == L'-' || s[i] == L':')) ++i;
                int j = i;
                while (j < len && (s[j] == L' ' || s[j] == L'\t')) ++j;
                setk(a, (j < len && s[j] == L'=') ? 1 : 0);
                continue;
            }
            ++i;
            continue;
        }
        if (st == 5) { /* quoted HTML/XML attribute value */
            if (c == L'"' || c == L'\'') { setk(i + 1, 2); ++i; st = 4; continue; }
            setk(i + 1, 2); ++i; continue;
        }
        if (st == 2) { /* inside block comment */
            if (L->beN && c == L->be[0] && i + L->beN <= len && !wmemcmp(s + i, L->be, L->beN)) {
                setk(i + L->beN, 3); i += L->beN; st = 0; continue;
            }
            setk(i + 1, 3); i++; continue;
        }
        if (st == 1) { /* inside string — any quote closes (carried state) */
            if (c == L'\\' && L->esc) { setk(MinVal(i + 2, len), 2); i += 2; continue; }
            if (c == L'"' || c == L'\'' || c == L'`') { setk(i + 1, 2); i++; st = 0; continue; }
            setk(i + 1, 2); i++; continue;
        }

        /* Block openers precede line comments (Lua: --[[ ... ]]).
           First-char gate avoids wmemcmp on every source character. */
        if (L->bsN && c == L->bs[0] && i + L->bsN <= len && !wmemcmp(s + i, L->bs, L->bsN)) {
            setk(i, 3); i += L->bsN; st = 2; continue;
        }
        /* line comments end the visible run at EOL */
        if ((L->lc1N && c == L->lc1[0] && i + L->lc1N <= len && !wmemcmp(s + i, L->lc1, L->lc1N))
            || (L->lc2N && c == L->lc2[0] && i + L->lc2N <= len && !wmemcmp(s + i, L->lc2, L->lc2N))) {
            flush(i); runA = i; cur = 3; i = len; break;
        }
        if (L->mode == 4 && c == L'"') { /* JSON property names differ from string values */
            int j = i + 1;
            while (j < len) {
                if (s[j] == L'\\' && j + 1 < len) { j += 2; continue; }
                if (s[j++] == L'"') break;
            }
            if (j <= len && j > i + 1 && s[j - 1] == L'"') {
                int k = j;
                while (k < len && (s[k] == L' ' || s[k] == L'\t')) ++k;
                setk(i, k < len && s[k] == L':' ? 1 : 2);
                i = j; setk(i, 0); continue;
            }
        }
        if (HasStrings(L) && (c == L'"' || c == L'\'' || c == L'`')) { st = 1; setk(i, 2); i++; continue; }

        if (IsDigit(c)) { /* number: 1, 1.5, 0x1f, 1_000, 1e-3 */
            int a = i;
            ++i;
            while (i < len && (IsHex(s[i]) || s[i] == L'.' || s[i] == L'_' || s[i] == L'\'')) i++;
            if (i < len && (s[i] == L'e' || s[i] == L'E')) {
                int e2 = i + 1;
                if (e2 < len && (s[e2] == L'+' || s[e2] == L'-')) e2++;
                if (e2 < len && IsDigit(s[e2])) i = e2;
                while (i < len && IsDigit(s[i])) i++;
            }
            setk(a, 4); continue;
        }

        if (IsIdentStart(c)) {
            if (L->dollar && c == L'$') { /* $variable — keyword color */
                int a = i;
                ++i;
                while (i < len && (IsIdentCh(s[i]) || s[i] == L'-' || s[i] == L'{')) i++;
                if (i < len && s[i] == L'}') i++;
                setk(a, 1); continue;
            }
            int a = i;
            while (i < len && IsIdentCh(s[i])) i++;
            /* INI/TOML keys and YAML mapping keys are highlighted independently. */
            if (L->mode == 1 || L->mode == 5) {
                int j = i;
                while (j < len && (s[j] == L' ' || s[j] == L'\t')) ++j;
                const WCHAR delim = L->mode == 5 ? L':' : L'=';
                setk(a, (j < len && s[j] == delim) ? 4 : (CodeIsKeyword(L, s + a, i - a) ? 1 : 0));
                continue;
            }
            setk(a, CodeIsKeyword(L, s + a, i - a) ? 1 : 0);
            continue;
        }

        /* per-language specials */
        if (L->mode == 1 && c == L'[') { /* INI section header → keyword */
            int a = i;
            while (i < len && s[i] != L']') i++;
            if (i < len) i++;
            setk(a, 1); continue;
        }
        if (L->mode == 2 && c == L'<') { /* HTML/XML element name */
            int a = i;
            ++i;
            if (i < len && (s[i] == L'/' || s[i] == L'!' || s[i] == L'?')) ++i;
            while (i < len && (IsIdentCh(s[i]) || s[i] == L':' || s[i] == L'-')) i++;
            setk(a, 1);
            st = 4;
            continue;
        }
        if (L->mode == 2 && c == L'>') { setk(i + 1, 1); i++; continue; }
        if (L->mode == 3 && c == L'#') { /* markdown heading → keyword to EOL */
            flush(i); runA = i; cur = 1; i = len; break;
        }
        if (L->mode == 3 && c == L'`') { /* `code` span → string color */
            int a = i;
            ++i;
            while (i < len && s[i] != L'`') i++;
            if (i < len) i++;
            setk(a, 2); continue;
        }

        i++;
    }
    flush(len);
    /* run table full: stretch the last run so the rest of the line is still drawn */
    if (n == maxOut && n > 0) out[n - 1].len = len - out[n - 1].start;
    *pstate = st;
    return n;
}
