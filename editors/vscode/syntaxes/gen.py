#!/usr/bin/env python3
"""Generate vlang.tmLanguage.json and vsl.tmLanguage.json. Keep the keyword lists in step with
editors/vim/syntax/*.vim and src/lexer.l. Run: python3 syntaxes/gen.py"""
import json
import os

here = os.path.dirname(os.path.abspath(__file__))


def words(ws):
    return r"\b(?:" + "|".join(ws.split()) + r")\b"


def comments():
    return {
        "patterns": [
            {"name": "comment.block.vlang", "begin": r"/\*", "end": r"\*/",
             "patterns": [{"include": "#todo"}]},
            {"name": "comment.line.double-slash.vlang", "begin": "//", "end": "$",
             "patterns": [{"include": "#todo"}]},
        ]
    }


def numbers(suffix=""):
    s = suffix
    return {
        "patterns": [
            {"name": "constant.numeric.hex", "match": r"\b0[xX][0-9a-fA-F][0-9a-fA-F_]*" + s + r"\b"},
            {"name": "constant.numeric.binary", "match": r"\b0[bB][01][01_]*" + s + r"\b"},
            {"name": "constant.numeric.octal", "match": r"\b0[oO][0-7][0-7_]*" + s + r"\b"},
            {"name": "constant.numeric.float", "match": r"\b\d[0-9_]*\.\d[0-9_]*(?:[eE][+-]?\d+)?[fF]?\b|\b\d[0-9_]*[eE][+-]?\d+[fF]?\b"},
            {"name": "constant.numeric.integer", "match": r"\b\d[0-9_]*" + s + r"\b"},
        ]
    }


escape = {"name": "constant.character.escape", "match": r"\\(?:[nrt0\\'\"]|x[0-9a-fA-F]{2})"}
bad_escape = {"name": "invalid.illegal.escape", "match": r"\\[^nrt0\\'\"x]"}

vlang = {
    "$schema": "https://raw.githubusercontent.com/martinring/tmlanguage/master/tmlanguage.json",
    "name": "vLang",
    "scopeName": "source.vlang",
    "patterns": [{"include": "#statements"}],
    "repository": {
        "statements": {"patterns": [
            {"include": "#comments"},
            {"include": "#import"},
            {"include": "#type-decl"},
            {"include": "#func-decl"},
            {"include": "#expression"},
        ]},
        "comments": comments(),
        "todo": {"name": "keyword.other.todo", "match": r"\b(?:TODO|FIXME|XXX|NOTE)\b"},
        "import": {
            "match": r"\b(import)\s+([A-Za-z_][\w.]*)(?:\s+(as)\s+([A-Za-z_]\w*))?",
            "captures": {"1": {"name": "keyword.control.import"}, "2": {"name": "entity.name.namespace"},
                         "3": {"name": "keyword.control.import"}, "4": {"name": "entity.name.namespace"}},
        },
        "type-decl": {
            "match": r"\b(class|struct|union|enum|interface)\s+([A-Za-z_]\w*)",
            "captures": {"1": {"name": "storage.type.vlang"}, "2": {"name": "entity.name.type"}},
        },
        "func-decl": {
            "match": r"\b(func)\s+([A-Za-z_]\w*)",
            "captures": {"1": {"name": "storage.type.function.vlang"}, "2": {"name": "entity.name.function"}},
        },
        "expression": {"patterns": [
            {"include": "#comments"},
            {"include": "#fstring"},
            {"include": "#string"},
            {"include": "#char"},
            {"include": "#numbers"},
            {"name": "meta.attribute.vlang", "match": r"@[A-Za-z_]\w*", "captures": {"0": {"name": "entity.name.function.decorator"}}},
            {"name": "keyword.control.vlang", "match": words("if else select match case default while for in break continue return defer try spawn delete")},
            {"name": "storage.type.function.vlang", "match": r"\bfunc\b"},
            {"name": "storage.type.vlang", "match": words("class struct union enum interface")},
            {"name": "keyword.other.vlang", "match": words("let import extern export extends implements override operator new weak asm unsafe")},
            {"name": "storage.modifier.vlang", "match": words("pub const readonly")},
            {"name": "support.type.primitive.vlang", "match": words("int i8 i16 i32 i64 isize u8 u16 u32 u64 usize bool byte void float f32 f64 string")},
            {"name": "support.type.builtin.vlang", "match": words("vector map deque queue channel span rawptr atomic mutex rwlock condvar once cancel_token simd")},
            {"name": "constant.language.boolean.vlang", "match": words("true false")},
            {"name": "constant.language.null.vlang", "match": r"\bnil\b"},
            {"name": "variable.language.this.vlang", "match": words("this super")},
            {"name": "keyword.other.reflect.vlang", "match": words("typename sizeof alignof offsetof fieldcount methodcount fieldname methodname invoke")},
            {"name": "support.function.builtin.vlang", "match": words("print println eprint eprintln readln parse_int error addr_of")},
            {"match": r"\b([A-Za-z_]\w*)\s*(?=\()", "captures": {"1": {"name": "entity.name.function.call.vlang"}}},
            {"name": "entity.name.type.vlang", "match": r"\b[A-Z][A-Za-z0-9_]*\b"},
            {"name": "keyword.operator.arrow.vlang", "match": r"->"},
            {"name": "keyword.operator.vlang", "match": r"\.\.\.|<<=?|>>=?|&&|\|\||[-+*/%=<>!&|^~]=?"},
            {"name": "punctuation.terminator.vlang", "match": ";"},
            {"name": "punctuation.accessor.vlang", "match": r"\."},
            {"begin": r"\(", "end": r"\)", "patterns": [{"include": "#expression"}]},
            {"begin": r"\[", "end": r"\]", "patterns": [{"include": "#expression"}]},
            {"begin": r"\{", "end": r"\}", "patterns": [{"include": "#statements"}]},
        ]},
        "numbers": numbers(),
        "string": {"name": "string.quoted.double.vlang", "begin": '"', "end": '"',
                   "patterns": [escape, bad_escape]},
        "char": {"name": "string.quoted.single.vlang", "match": r"'(?:[^'\\]|\\(?:[nrt0\\'\"]|x[0-9a-fA-F]{2}))'",
                 "captures": {"0": {"patterns": [escape]}}},
        # f"..{expr:spec}.." strings: {{ and }} are braces
        "fstring": {"name": "string.interpolated.vlang", "begin": r'\bf"', "end": '"',
                    "patterns": [
                        escape, bad_escape,
                        {"name": "constant.character.escape.brace.vlang", "match": r"\{\{|\}\}"},
                        {"name": "meta.interpolation.vlang", "begin": r"\{", "end": r"\}",
                         "beginCaptures": {"0": {"name": "punctuation.section.interpolation.begin.vlang"}},
                         "endCaptures": {"0": {"name": "punctuation.section.interpolation.end.vlang"}},
                         "contentName": "source.vlang.embedded",
                         "patterns": [
                             {"name": "constant.other.format-spec.vlang", "match": r":[^}\"]*(?=\})"},
                             {"include": "#expression"},
                         ]},
                    ]},
    },
}

vsl = {
    "$schema": "https://raw.githubusercontent.com/martinring/tmlanguage/master/tmlanguage.json",
    "name": "Vitra Shader Language",
    "scopeName": "source.vsl",
    "patterns": [{"include": "#all"}],
    "repository": {
        "all": {"patterns": [
            {"include": "#comments"},
            {"include": "#numbers"},
            {"name": "string.quoted.double.vsl", "begin": '"', "end": '"', "patterns": [escape, bad_escape]},
            {"match": r"\b(func)\s+([A-Za-z_]\w*)",
             "captures": {"1": {"name": "storage.type.function.vsl"}, "2": {"name": "entity.name.function"}}},
            {"name": "entity.name.function.decorator.vsl", "match": r"@(?:vertex|fragment|compute)\b"},
            {"name": "keyword.control.vsl", "match": words("if else for while return break continue discard")},
            {"name": "keyword.other.vsl", "match": words("func let")},
            {"name": "storage.modifier.vsl", "match": words("const uniform texture in out varying")},
            {"name": "constant.language.boolean.vsl", "match": words("true false")},
            {"name": "support.type.vsl", "match": words("f32 i32 u32 bool void vec2 vec3 vec4 ivec2 ivec3 ivec4 mat4 sampler2D")},
            {"name": "variable.language.vsl", "match": words("vertex_index instance_index frag_coord front_facing")},
            {"name": "support.function.builtin.vsl", "match": words("dot cross normalize length clamp mix max min pow sqrt abs sin cos floor fract reflect smoothstep sample")},
            {"match": r"\b([A-Za-z_]\w*)\s*(?=\()", "captures": {"1": {"name": "entity.name.function.call.vsl"}}},
            {"match": r"\.([xyzw]{1,4}|[rgba]{1,4})\b", "captures": {"1": {"name": "variable.other.swizzle.vsl"}}},
            {"name": "keyword.operator.vsl", "match": r"->|<<=?|>>=?|&&|\|\||[-+*/%=<>!&|^~]=?"},
        ]},
        "comments": comments(),
        "todo": {"name": "keyword.other.todo", "match": r"\b(?:TODO|FIXME|XXX|NOTE)\b"},
        "numbers": numbers("[uU]?"),
    },
}

for name, grammar in (("vlang", vlang), ("vsl", vsl)):
    with open(os.path.join(here, name + ".tmLanguage.json"), "w", encoding="utf-8") as f:
        json.dump(grammar, f, indent=2, ensure_ascii=False)
        f.write("\n")
