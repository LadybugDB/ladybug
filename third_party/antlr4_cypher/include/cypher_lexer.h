
// Generated from Cypher.g4 by ANTLR 4.13.1

#pragma once


#include "antlr4-runtime.h"




class  CypherLexer : public antlr4::Lexer {
public:
  enum {
    T__0 = 1, T__1 = 2, T__2 = 3, T__3 = 4, T__4 = 5, T__5 = 6, T__6 = 7, 
    T__7 = 8, T__8 = 9, T__9 = 10, T__10 = 11, T__11 = 12, T__12 = 13, T__13 = 14, 
    T__14 = 15, T__15 = 16, T__16 = 17, T__17 = 18, T__18 = 19, T__19 = 20, 
    T__20 = 21, T__21 = 22, T__22 = 23, T__23 = 24, T__24 = 25, T__25 = 26, 
    T__26 = 27, T__27 = 28, T__28 = 29, T__29 = 30, T__30 = 31, T__31 = 32, 
    T__32 = 33, T__33 = 34, T__34 = 35, T__35 = 36, T__36 = 37, T__37 = 38, 
    T__38 = 39, T__39 = 40, T__40 = 41, T__41 = 42, T__42 = 43, T__43 = 44, 
    T__44 = 45, ACYCLIC = 46, ANY = 47, ADD = 48, ALL = 49, ALTER = 50, 
    ANALYZE = 51, AND = 52, AS = 53, ASC = 54, ASCENDING = 55, ATTACH = 56, 
    BEGIN = 57, BY = 58, CALL = 59, CASE = 60, CAST = 61, CHECKPOINT = 62, 
    COLUMN = 63, COMMENT = 64, COMMIT = 65, COMMIT_SKIP_CHECKPOINT = 66, 
    CONSTRAINT = 67, CONSTRAINTS = 68, CONTAINS = 69, COPY = 70, COUNT = 71, 
    CREATE = 72, CSR = 73, CYCLE = 74, DATABASE = 75, DBTYPE = 76, DEFAULT = 77, 
    DELETE = 78, DESC = 79, DESCENDING = 80, DETACH = 81, DISTINCT = 82, 
    DROP = 83, ELSE = 84, END = 85, ENDS = 86, EXISTS = 87, EXPLAIN = 88, 
    EXPORT = 89, EXTENSION = 90, FALSE = 91, FROM = 92, FORCE = 93, FOR = 94, 
    GLOB = 95, GRAPH = 96, GROUP = 97, HASH = 98, HEADERS = 99, HINT = 100, 
    IMPORT = 101, INDEX = 102, IF = 103, IN = 104, INCREMENT = 105, INSTALL = 106, 
    IS = 107, JOIN = 108, KEY = 109, LIMIT = 110, LIST = 111, LOAD = 112, 
    LOGICAL = 113, MACRO = 114, MATCH = 115, MAXVALUE = 116, MERGE = 117, 
    MINVALUE = 118, MULTI_JOIN = 119, NO = 120, NODE = 121, NOT = 122, NONE = 123, 
    NULL_ = 124, ON = 125, ONLY = 126, OPTIONS = 127, OPTIONAL = 128, OR = 129, 
    ORDER = 130, PRIMARY = 131, PROFILE = 132, PROJECT = 133, RANGE = 134, 
    READ = 135, REL = 136, RENAME = 137, REQUIRE = 138, RETURN = 139, ROLLBACK = 140, 
    ROLLBACK_SKIP_CHECKPOINT = 141, SEQUENCE = 142, SET = 143, SHOW = 144, 
    SORTED = 145, SHORTEST = 146, START = 147, STARTS = 148, STRUCT = 149, 
    TABLE = 150, THEN = 151, TO = 152, TRAIL = 153, TRANSACTION = 154, TRUE = 155, 
    TYPE = 156, UNION = 157, UNIQUE = 158, UNWIND = 159, UNINSTALL = 160, 
    UPDATE = 161, USE = 162, WHEN = 163, WHERE = 164, WITH = 165, WRITE = 166, 
    WSHORTEST = 167, XOR = 168, SINGLE = 169, YIELD = 170, USER = 171, PARTITION = 172, 
    PARTITIONS = 173, PASSWORD = 174, ROLE = 175, MAP = 176, INTERVAL = 177, 
    DECIMAL = 178, STAR = 179, L_SKIP = 180, INVALID_NOT_EQUAL = 181, COLON = 182, 
    DOTDOT = 183, MINUS = 184, FACTORIAL = 185, StringLiteral = 186, EscapedChar = 187, 
    DecimalInteger = 188, HexLetter = 189, HexDigit = 190, Digit = 191, 
    NonZeroDigit = 192, NonZeroOctDigit = 193, ZeroDigit = 194, ExponentDecimalReal = 195, 
    RegularDecimalReal = 196, UnescapedSymbolicName = 197, IdentifierStart = 198, 
    IdentifierPart = 199, EscapedSymbolicName = 200, SP = 201, WHITESPACE = 202, 
    CypherComment = 203, Unknown = 204
  };

  explicit CypherLexer(antlr4::CharStream *input);

  ~CypherLexer() override;


  std::string getGrammarFileName() const override;

  const std::vector<std::string>& getRuleNames() const override;

  const std::vector<std::string>& getChannelNames() const override;

  const std::vector<std::string>& getModeNames() const override;

  const antlr4::dfa::Vocabulary& getVocabulary() const override;

  antlr4::atn::SerializedATNView getSerializedATN() const override;

  const antlr4::atn::ATN& getATN() const override;

  // By default the static state used to implement the lexer is lazily initialized during the first
  // call to the constructor. You can call this function if you wish to initialize the static state
  // ahead of time.
  static void initialize();

private:

  // Individual action functions triggered by action() above.

  // Individual semantic predicate functions triggered by sempred() above.

};

