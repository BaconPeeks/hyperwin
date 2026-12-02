#!/usr/bin/env python3
"""Generate extensible HwGL call metadata and stubs for host & guest.

Usage:
  gen_gl.py <mesa_glapi_gen_dir> <wdk_gldrv_h> <gladio_gl_calls_c_or_none> <out_dir>

Reads Mesa's XML GL registry (gl_and_es_API.xml via gl_XML.py), WDK gldrv.h for
Windows' 336-entry GLCLTPROCTABLE, and optionally Gladio's gl_calls.c for safe
symbol renaming inside libhwgl_gladio.so.

Writes into <out_dir>:
  - hwgl_funcs.h     (schema hash, enum hwgl_func_id, hwgl_pname_count, func meta)
  - hwgl_guest.inc   (2340+ APIENTRY thunks, 336-entry GLCLTPROCTABLE, proc table)
  - hwgl_host.inc    (canonical name list + typed host dispatch switch)
  - gladio_rename.h  (optional symbol prefixing for Gladio client translation units)
  - gladio_symtab.inc (optional sorted proc lookup table for Gladio driver)
"""
from __future__ import annotations

import hashlib
import pathlib
import re
import sys
from typing import Optional

GEN_DIR = pathlib.Path(sys.argv[1]).resolve()
GLDRV_H = pathlib.Path(sys.argv[2]).resolve()
GLADIO_CALLS = pathlib.Path(sys.argv[3]).resolve() if sys.argv[3] not in ("-", "none", "") else None
OUT_DIR = pathlib.Path(sys.argv[4]).resolve()
OUT_DIR.mkdir(parents=True, exist_ok=True)

sys.path.insert(0, str(GEN_DIR))
import gl_XML  # type: ignore
import marshal_XML  # type: ignore

# ---------------------------------------------------------------------------
# Semantic classifications beyond simple scalar / inline counted arrays
# ---------------------------------------------------------------------------

# Custom-handled on both guest and host (still routed through HWGL_OP_CALL with
# their generated HWGL_FN_<Name> ID).
CUSTOM_FUNCS = {
    # Flush / Sync / Errors / State cache hooks
    "Flush", "Finish", "GetError",
    "FenceSync", "IsSync", "DeleteSync", "ClientWaitSync", "WaitSync", "GetSynciv",

    # Immutable / queried strings
    "GetString", "GetStringi",
    "GetProgramStringARB", "GetProgramStringNV", "GetNamedProgramStringEXT",

    # Pixel store & pixel/texture transfers (pack/unpack alignment & PBO support)
    "PixelStorei", "PixelStoref",
    "Bitmap", "DrawPixels", "PolygonStipple", "GetPolygonStipple", "GetnPolygonStippleARB",
    "TexImage1D", "TexImage2D", "TexImage3D",
    "TexSubImage1D", "TexSubImage2D", "TexSubImage3D",
    "TextureSubImage1D", "TextureSubImage2D", "TextureSubImage3D",
    "TextureImage1DEXT", "TextureImage2DEXT", "TextureImage3DEXT",
    "TextureSubImage1DEXT", "TextureSubImage2DEXT", "TextureSubImage3DEXT",
    "MultiTexImage1DEXT", "MultiTexImage2DEXT", "MultiTexImage3DEXT",
    "MultiTexSubImage1DEXT", "MultiTexSubImage2DEXT", "MultiTexSubImage3DEXT",
    "CompressedTexImage1D", "CompressedTexImage2D", "CompressedTexImage3D",
    "CompressedTexSubImage1D", "CompressedTexSubImage2D", "CompressedTexSubImage3D",
    "CompressedTextureImage1DEXT", "CompressedTextureImage2DEXT", "CompressedTextureImage3DEXT",
    "CompressedTextureSubImage1D", "CompressedTextureSubImage2D", "CompressedTextureSubImage3D",
    "CompressedTextureSubImage1DEXT", "CompressedTextureSubImage2DEXT", "CompressedTextureSubImage3DEXT",
    "CompressedMultiTexImage1DEXT", "CompressedMultiTexImage2DEXT", "CompressedMultiTexImage3DEXT",
    "CompressedMultiTexSubImage1DEXT", "CompressedMultiTexSubImage2DEXT", "CompressedMultiTexSubImage3DEXT",
    "ReadPixels", "ReadnPixelsARB",
    "GetTexImage", "GetnTexImageARB", "GetTextureImage", "GetTextureSubImage",
    "GetTextureImageEXT", "GetMultiTexImageEXT",
    "GetCompressedTexImage", "GetCompressedTextureImage", "GetCompressedTextureSubImage",
    "GetnCompressedTexImageARB", "GetCompressedTextureImageEXT", "GetCompressedMultiTexImageEXT",
    "ClearTexImage", "ClearTexSubImage",
    "ClearBufferData", "ClearBufferSubData",
    "ClearNamedBufferData", "ClearNamedBufferSubData",
    "ClearNamedBufferDataEXT", "ClearNamedBufferSubDataEXT",

    # Buffer bindings & host/guest mapping shadow
    "BindBuffer", "BindBufferBase", "BindBufferRange", "DeleteBuffers",
    "BindBuffersBase", "BindBuffersRange",
    "MapBuffer", "MapBufferRange", "UnmapBuffer", "FlushMappedBufferRange",
    "MapNamedBuffer", "MapNamedBufferRange", "UnmapNamedBuffer", "FlushMappedNamedBufferRange",
    "MapNamedBufferEXT", "MapNamedBufferRangeEXT", "UnmapNamedBufferEXT", "FlushMappedNamedBufferRangeEXT",
    "GetBufferSubData", "GetNamedBufferSubData", "GetNamedBufferSubDataEXT",
    "GetBufferPointerv", "GetNamedBufferPointerv", "GetNamedBufferPointervEXT",

    # VAO & client-side vertex array pointers + draw calls
    "GenVertexArrays", "CreateVertexArrays", "DeleteVertexArrays", "BindVertexArray",
    "ClientActiveTexture", "EnableClientState", "DisableClientState",
    "EnableVertexAttribArray", "EnableVertexArrayAttrib",
    "DisableVertexAttribArray", "DisableVertexArrayAttrib",
    "VertexAttribDivisor",
    "VertexPointer", "NormalPointer", "ColorPointer", "SecondaryColorPointer",
    "IndexPointer", "FogCoordPointer", "EdgeFlagPointer", "TexCoordPointer",
    "VertexAttribPointer", "VertexAttribIPointer", "VertexAttribLPointer",
    "InterleavedArrays", "MultiTexCoordPointerEXT", "PointSizePointerOES",
    "VertexPointerEXT", "NormalPointerEXT", "ColorPointerEXT",
    "TexCoordPointerEXT", "EdgeFlagPointerEXT", "IndexPointerEXT",
    "VertexAttribPointerNV",
    "GetVertexAttribPointerv", "GetPointerv", "GetPointerIndexedvEXT",
    "GetVertexArrayPointervEXT", "GetVertexArrayPointeri_vEXT",
    "DrawArrays", "DrawElements", "DrawRangeElements",
    "DrawArraysInstanced", "DrawArraysInstancedBaseInstance",
    "DrawElementsInstanced", "DrawElementsBaseVertex",
    "DrawRangeElementsBaseVertex", "DrawElementsInstancedBaseVertex",
    "DrawElementsInstancedBaseInstance", "DrawElementsInstancedBaseVertexBaseInstance",
    "DrawElementsInstancedBaseVertexBaseInstanceDrawID",
    "MultiDrawArrays", "MultiDrawElements", "MultiDrawElementsBaseVertex",
    "DrawArraysIndirect", "DrawElementsIndirect",
    "MultiDrawArraysIndirect", "MultiDrawElementsIndirect",
    "ArrayElement",
    "CallLists",

    # Shaders, programs, introspection, labels, queries
    "ShaderSource", "CreateShaderProgramv", "CompileShaderIncludeARB",
    "TransformFeedbackVaryings",
    "GetShaderInfoLog", "GetProgramInfoLog", "GetShaderSource",
    "GetProgramPipelineInfoLog", "GetInfoLogARB",
    "GetObjectLabel", "GetObjectLabelEXT", "ObjectPtrLabel", "GetObjectPtrLabel",
    "GetProgramResourceName", "GetActiveSubroutineUniformName", "GetActiveSubroutineName",
    "GetActiveUniformName", "GetActiveUniformBlockName", "GetNamedStringARB",
    "GetActiveAttrib", "GetActiveUniform", "GetTransformFeedbackVarying",
    "GetAttachedShaders", "GetAttachedObjectsARB",
    "GetUniformIndices", "GetActiveUniformsiv", "GetActiveUniformBlockiv",
    "GetProgramBinary", "ProgramBinary",
    "GetProgramResourceiv",
    "GetUniformfv", "GetUniformiv", "GetUniformuiv", "GetUniformdv",
    "GetUniformi64vARB", "GetUniformui64vARB",
    "GetnUniformfvARB", "GetnUniformivARB", "GetnUniformuivARB", "GetnUniformdvARB",
    "GetnUniformi64vARB", "GetnUniformui64vARB",
    "GetMultisamplefv", "GetShaderPrecisionFormat", "GetDebugMessageLog",
    "GetIntegerv", "GetFloatv", "GetDoublev", "GetBooleanv", "GetInteger64v",
    "GetUnsignedBytevEXT", "GetUnsignedBytei_vEXT",
    "GetNamedStringivARB", "GetNamedProgramLocalParameterfvEXT", "GetNamedProgramLocalParameterdvEXT",
}

# Genuinely host-unforwardable legacy/OS-handle/callback/vendor extensions -> clean no-op/0
UNSUPPORTED_FUNCS = {
    "DebugMessageCallback",
    "FeedbackBuffer", "SelectBuffer",
    "ColorTable", "GetColorTable", "ColorSubTable",
    "ConvolutionFilter1D", "ConvolutionFilter2D", "GetConvolutionFilter",
    "SeparableFilter2D", "GetSeparableFilter",
    "GetHistogram", "GetMinmax",
    "GetnColorTableARB", "GetnConvolutionFilterARB", "GetnSeparableFilterARB",
    "GetnHistogramARB", "GetnMinmaxARB",
    "GetnMapdvARB", "GetnMapfvARB", "GetnMapivARB",
    "GetnPixelMapfvARB", "GetnPixelMapuivARB", "GetnPixelMapusvARB",
    "GetPerfMonitorGroupsAMD", "GetPerfMonitorCountersAMD",
    "GetPerfMonitorGroupStringAMD", "GetPerfMonitorCounterStringAMD",
    "GetPerfMonitorCounterInfoAMD", "GenPerfMonitorsAMD", "DeletePerfMonitorsAMD",
    "SelectPerfMonitorCountersAMD", "GetPerfMonitorCounterDataAMD",
    "GetFirstPerfQueryIdINTEL", "GetNextPerfQueryIdINTEL", "GetPerfQueryIdByNameINTEL",
    "GetPerfQueryInfoINTEL", "GetPerfCounterInfoINTEL", "CreatePerfQueryINTEL",
    "GetPerfQueryDataINTEL",
    "DrawElementsUserBuf", "DrawElementsUserBufPacked", "MultiDrawElementsUserBuf",
    "MultiModeDrawElementsIBM",
    "InternalReleaseBufferMESA", "AddClientPointerRangeMESA", "ReleaseClientPointerRangeMESA",
    "EGLImageTargetTexture2DOES", "EGLImageTargetRenderbufferStorageOES",
    "EGLImageTargetTexStorageEXT", "EGLImageTargetTextureStorageEXT",
    "ImportMemoryWin32HandleEXT", "ImportMemoryWin32NameEXT",
    "ImportSemaphoreWin32HandleEXT", "ImportSemaphoreWin32NameEXT",
    "TexStorageAttribs2DEXT", "TexStorageAttribs3DEXT",
    "Map1d", "Map1f", "Map2d", "Map2f",
    "GetMapdv", "GetMapfv", "GetMapiv",
}

# Wire element types and their byte sizes in host/guest C buffers
ELEM_TYPES = {
    "GLboolean": ("uint8_t", 1),
    "GLbyte": ("int8_t", 1),
    "GLubyte": ("uint8_t", 1),
    "GLchar": ("char", 1),
    "char": ("char", 1),
    "GLcharARB": ("GLcharARB", 1),
    "GLshort": ("int16_t", 2),
    "GLushort": ("uint16_t", 2),
    "GLhalfNV": ("uint16_t", 2),
    "int": ("int32_t", 4),
    "GLint": ("int32_t", 4),
    "GLuint": ("uint32_t", 4),
    "GLenum": ("uint32_t", 4),
    "GLsizei": ("int32_t", 4),
    "GLbitfield": ("uint32_t", 4),
    "GLhandleARB": ("uint32_t", 4),
    "GLfloat": ("float", 4),
    "GLclampf": ("float", 4),
    "float": ("float", 4),
    "GLfixed": ("int32_t", 4),
    "GLclampx": ("int32_t", 4),
    "GLdouble": ("double", 8),
    "GLclampd": ("double", 8),
    "GLint64": ("int64_t", 8),
    "GLuint64": ("uint64_t", 8),
    "GLuint64EXT": ("uint64_t", 8),
    # Variable-width on 32-bit vs 64-bit C ABI -> serialized as int64_t/uint64_t on wire!
    "GLintptr": ("int64_t", 8),
    "GLsizeiptr": ("int64_t", 8),
    "GLvoid": ("uint8_t", 1),
    "void": ("uint8_t", 1),
}

# Scalar wire slot types
SCALAR_WIRE = {
    "GLenum": ("uint32_t", "uint32_t"),
    "GLboolean": ("uint32_t", "GLboolean"),
    "GLbyte": ("int32_t", "GLbyte"),
    "GLubyte": ("uint32_t", "GLubyte"),
    "GLshort": ("int32_t", "GLshort"),
    "GLushort": ("uint32_t", "GLushort"),
    "GLhalfNV": ("uint32_t", "GLhalfNV"),
    "GLint": ("int32_t", "GLint"),
    "GLuint": ("uint32_t", "GLuint"),
    "GLbitfield": ("uint32_t", "GLbitfield"),
    "GLsizei": ("int32_t", "GLsizei"),
    "GLhandleARB": ("uint32_t", "GLhandleARB"),
    "int": ("int32_t", "int"),
    "GLfloat": ("float", "GLfloat"),
    "GLclampf": ("float", "GLclampf"),
    "float": ("float", "float"),
    "GLfixed": ("int32_t", "GLfixed"),
    "GLclampx": ("int32_t", "GLclampx"),
    "GLintptr": ("int64_t", "GLintptr"),
    "GLsizeiptr": ("int64_t", "GLsizeiptr"),
    "GLint64": ("int64_t", "GLint64"),
    "GLuint64": ("uint64_t", "GLuint64"),
    "GLuint64EXT": ("uint64_t", "GLuint64EXT"),
    "GLdouble": ("double", "GLdouble"),
    "GLclampd": ("double", "GLclampd"),
    "GLsync": ("uint32_t", "GLsync"),  # mapped id via sync table
}

# Functions with explicit count multipliers or special counted parameters
# func_name -> dict(param_name -> spec)
# spec: ("count", expr, scale, is_out) or ("pname", pname_arg, is_out) or ("strlen",) or ("cstr",)
SPECIAL_PARAM_RULES = {
    "ClearBufferiv": {"value": ("expr", "(buffer == 0x1800 /* GL_COLOR */ ? 4u : 1u)", False)},
    "ClearBufferuiv": {"value": ("expr", "(buffer == 0x1800 /* GL_COLOR */ ? 4u : 1u)", False)},
    "ClearBufferfv": {"value": ("expr", "(buffer == 0x1800 /* GL_COLOR */ ? 4u : 1u)", False)},
    "ClearNamedFramebufferiv": {"value": ("expr", "(buffer == 0x1800 /* GL_COLOR */ ? 4u : 1u)", False)},
    "ClearNamedFramebufferuiv": {"value": ("expr", "(buffer == 0x1800 /* GL_COLOR */ ? 4u : 1u)", False)},
    "ClearNamedFramebufferfv": {"value": ("expr", "(buffer == 0x1800 /* GL_COLOR */ ? 4u : 1u)", False)},
    "DepthRangeArrayfvOES": {"v": ("expr", "(count > 0 ? (uint32_t)count * 2u : 0u)", False)},
    "WindowRectanglesEXT": {"box": ("expr", "(count > 0 ? (uint32_t)count * 4u : 0u)", False)},
    "FramebufferSampleLocationsfvARB": {"v": ("expr", "(count > 0 ? (uint32_t)count * 2u : 0u)", False)},
    "NamedFramebufferSampleLocationsfvARB": {"v": ("expr", "(count > 0 ? (uint32_t)count * 2u : 0u)", False)},
    "BufferStorage": {"data": ("expr", "(size > 0 ? (uint64_t)size : 0ull)", False)},
    "NamedBufferStorage": {"data": ("expr", "(size > 0 ? (uint64_t)size : 0ull)", False)},
    "NamedBufferStorageEXT": {"data": ("expr", "(size > 0 ? (uint64_t)size : 0ull)", False)},
    "NamedBufferData": {"data": ("expr", "(size > 0 ? (uint64_t)size : 0ull)", False)},
    "NamedBufferDataEXT": {"data": ("expr", "(size > 0 ? (uint64_t)size : 0ull)", False)},
    "NamedBufferSubData": {"data": ("expr", "(size > 0 ? (uint64_t)size : 0ull)", False)},
    "NamedBufferSubDataEXT": {"data": ("expr", "(size > 0 ? (uint64_t)size : 0ull)", False)},
    "StringMarkerGREMEDY": {"string": ("expr", "(len > 0 ? (uint64_t)len : (string ? (uint64_t)strlen((const char *)string) + 1ull : 0ull))", False)},
    "GetInternalformativ": {"params": ("expr", "(bufSize > 0 ? (uint32_t)bufSize : 0u)", True)},
    "GetInternalformati64v": {"params": ("expr", "(bufSize > 0 ? (uint32_t)bufSize : 0u)", True)},
    "GetUniformSubroutineuiv": {"params": ("expr", "1u", True)},
}

# Functions whose XML counter parameter had a scale factor (e.g. VertexAttribs* or UniformMatrix*)
# Note XML p.count_scale already gives this cleanly; verify glUniformMatrix* etc.!

# Extra pname counts missing from gl_API.xml <enum count=...>
EXTRA_PNAME_COUNTS = {
    0x8267: 3,  # GL_COMPUTE_WORK_GROUP_SIZE
    0x8E50: 2,  # GL_SAMPLE_POSITION
    0x0C22: 4,  # GL_COLOR_CLEAR_VALUE
    0x0C23: 4,  # GL_COLOR_WRITEMASK
    0x0BA2: 4,  # GL_VIEWPORT
    0x0C10: 4,  # GL_SCISSOR_BOX
    0x0B70: 2,  # GL_DEPTH_RANGE
    0x0B12: 2,  # GL_POINT_SIZE_RANGE
    0x0B22: 2,  # GL_LINE_WIDTH_RANGE
    0x846E: 2,  # GL_ALIASED_LINE_WIDTH_RANGE
    0x846D: 2,  # GL_ALIASED_POINT_SIZE_RANGE
    0x821B: 1,  # GL_MAJOR_VERSION
    0x821C: 1,  # GL_MINOR_VERSION
    0x821D: 1,  # GL_NUM_EXTENSIONS
    0x8259: 1,  # GL_ACTIVE_PROGRAM
    0x8B84: 1,  # GL_INFO_LOG_LENGTH
    0x8B88: 1,  # GL_SHADER_SOURCE_LENGTH
    0x8B86: 1,  # GL_ACTIVE_UNIFORMS
    0x8B87: 1,  # GL_ACTIVE_UNIFORM_MAX_LENGTH
    0x8B89: 1,  # GL_ACTIVE_ATTRIBUTES
    0x8B8A: 1,  # GL_ACTIVE_ATTRIBUTE_MAX_LENGTH
    0x8A36: 1,  # GL_ACTIVE_UNIFORM_BLOCKS
    0x8A35: 1,  # GL_ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH
    0x8B81: 1,  # GL_COMPILE_STATUS
    0x8B82: 1,  # GL_LINK_STATUS
    0x8B83: 1,  # GL_VALIDATE_STATUS
    0x8B80: 1,  # GL_DELETE_STATUS
    0x8B4F: 1,  # GL_SHADER_TYPE
}


def strip_base_type(type_str: str) -> str:
    t = type_str.replace("const ", "").replace("*", "").strip()
    return " ".join(t.split())


def real_params(f):
    return [p for p in f.parameters if not getattr(p, "is_padding", False)]


def param_is_out(func_name: str, param) -> bool:
    t = param.type_string()
    # Non-const pointee is output in OpenGL (except explicitly handled custom/unsupported)
    return not t.startswith("const ")


def classify_func(f):
    """Return ('unsupported', None) | ('custom', None) | ('auto', [(param, spec), ...])."""
    name = f.name
    if name in UNSUPPORTED_FUNCS:
        return ("unsupported", None)
    if name in CUSTOM_FUNCS:
        return ("custom", None)

    params = real_params(f)
    pnames = [p.name for p in params]
    pname_set = set(pnames)
    special = SPECIAL_PARAM_RULES.get(name, {})

    specs = []
    for p in params:
        t = p.type_string()
        if not p.is_pointer():
            if t not in SCALAR_WIRE:
                raise RuntimeError(f"Unknown scalar type {t!r} in gl{name}")
            specs.append((p, ("scalar", SCALAR_WIRE[t])))
            continue

        base = strip_base_type(t)
        is_ptr_ptr = t.count("*") > 1
        if is_ptr_ptr or p.is_image() or base not in ELEM_TYPES:
            raise RuntimeError(f"Unhandled pointer param in gl{name}: {t} {p.name}")

        if p.name in special:
            mode, arg, is_out = special[p.name]
            specs.append((p, ("array_expr", base, ELEM_TYPES[base], arg, is_out)))
            continue

        is_out = param_is_out(name, p)

        # 1. Fixed count in XML
        if p.count > 0:
            total = p.count * max(1, p.count_scale)
            specs.append((p, ("array_fixed", base, ELEM_TYPES[base], total, is_out)))
            continue

        # 2. String parameters (strlen(s) + 1)
        if not is_out and base in ("GLchar", "char", "GLcharARB") and not p.counter:
            specs.append((p, ("cstr",)))
            continue
        if not is_out and p.counter and "strlen(" in p.counter:
            specs.append((p, ("cstr",)))
            continue

        # 3. Explicitly XML counter referencing another param
        if p.counter and p.counter in pname_set:
            scale = max(1, p.count_scale)
            expr = f"({p.counter} > 0 ? (uint64_t){p.counter} * {scale}ull : 0ull)"
            specs.append((p, ("array_expr", base, ELEM_TYPES[base], expr, is_out)))
            continue

        # 4. XML variable_param (enum pname sizing)
        if p.count_parameter_list:
            pname_arg = p.count_parameter_list[0]
            # CallLists has ('type', ...) with counter='n' (handled below if counter not matched)
            if p.counter and p.counter in pname_set:
                raise RuntimeError(f"Both counter and count_parameter_list in gl{name}: {p.name}")
            specs.append((p, ("array_pname", base, ELEM_TYPES[base], pname_arg, is_out)))
            continue

        # 5. Gen* / Create* object name allocation functions
        if is_out and re.match(r"^(Gen|Create)[A-Z]", name):
            cnt_param = None
            for cp in params:
                if not cp.is_pointer() and cp.name in ("n", "count"):
                    cnt_param = cp.name
                    break
            if cnt_param:
                expr = f"({cnt_param} > 0 ? (uint64_t){cnt_param} : 0ull)"
                specs.append((p, ("array_expr", base, ELEM_TYPES[base], expr, True)))
                continue

        # 6. *Parameter*v / TexEnv / TexGen / Get*v / Get*i_v with a pname/cap/value/target enum arg
        enum_arg = None
        for cand_name in ("pname", "cap", "value"):
            for ep in params:
                if not ep.is_pointer() and ep.type_string() == "GLenum" and ep.name == cand_name:
                    enum_arg = ep.name
                    break
            if enum_arg:
                break
        if not enum_arg and name.endswith("i_v"):
            for ep in params:
                if not ep.is_pointer() and ep.type_string() == "GLenum" and ep.name == "target":
                    enum_arg = ep.name
                    break
        if enum_arg and any(k in name for k in ("Parameter", "Get", "TexEnv", "TexGen")):
            specs.append((p, ("array_pname", base, ELEM_TYPES[base], enum_arg, is_out)))
            continue

        # 7. GLubyte * C string? Wait: only glGetString* are custom; no auto GLubyte* outputs remain
        raise RuntimeError(
            f"Unclassified pointer parameter in gl{name}({t} {p.name}): "
            f"count={p.count} counter={p.counter} vpl={p.count_parameter_list} out={p.is_output}"
        )

    return ("auto", specs)


def main():
    api = gl_XML.parse_GL_API(
        str(GEN_DIR / "gl_and_es_API.xml"),
        marshal_XML.marshal_item_factory(),
    )
    funcs = sorted(api.functionIterateAll(), key=lambda f: f.name)

    # Extra Gladio entrypoints/aliases present in Winlator's gl_calls.c
    extra_aliases = {
        "FramebufferTextureARB": "FramebufferTexture",
        "FramebufferTextureLayerARB": "FramebufferTextureLayer",
        "PolygonOffsetEXT": "PolygonOffset",
        "GetIntegeri_vEXT": "GetIntegeri_v",
    }

    # Build canonical IDs (1..N)
    func_ids = {f.name: idx + 1 for idx, f in enumerate(funcs)}
    classified = {}
    sig_lines = []
    for f in funcs:
        cls = classify_func(f)
        classified[f.name] = cls
        args_sig = ",".join(f"{p.type_string()} {p.name}" for p in real_params(f))
        sig_lines.append(f"{func_ids[f.name]}:{f.return_type}:gl{f.name}({args_sig})")

    schema_hash = int(hashlib.sha256("\n".join(sig_lines).encode()).hexdigest()[:8], 16)

    # Collect enum counts from gl_and_es_API.xml + extras
    enum_counts = {}
    for e in api.enums_by_name.values():
        dc = getattr(e, "default_count", -1)
        if dc > 1:
            enum_counts[e.value] = max(enum_counts.get(e.value, 1), dc)
    for k, v in EXTRA_PNAME_COUNTS.items():
        if v > 1:
            enum_counts[k] = max(enum_counts.get(k, 1), v)
        else:
            enum_counts.setdefault(k, 1)

    # Parse WDK gldrv.h 336-entry GLDISPATCHTABLE
    gldrv_text = GLDRV_H.read_text(encoding="utf-8", errors="replace")
    table_text = gldrv_text.split("typedef struct _GLDISPATCHTABLE", 1)[1].split("} GLDISPATCHTABLE", 1)[0]
    wdk_names = re.findall(r"\(APIENTRY\s*\*\s*(gl\w+)\s*\)", table_text)
    if len(wdk_names) != 336 or len(set(wdk_names)) != 336:
        raise RuntimeError(f"Expected 336 WDK GL entries, got {len(wdk_names)}")

    # Map every GL entrypoint ("gl...") -> canonical function
    entry_to_canon = {}
    for f in funcs:
        for ep in f.entry_points:
            entry_to_canon["gl" + ep] = f
    for alias, canon in extra_aliases.items():
        if canon in {f.name: f for f in funcs}:
            entry_to_canon["gl" + alias] = next(f for f in funcs if f.name == canon)

    for wn in wdk_names:
        if wn not in entry_to_canon:
            raise RuntimeError(f"WDK dispatch entry {wn} missing from GL XML")

    # -----------------------------------------------------------------------
    # 1. hwgl_funcs.h
    # -----------------------------------------------------------------------
    h_lines = [
        "/* Generated by gpu/host/hwgl/gen_gl.py from Mesa gl_and_es_API.xml; DO NOT EDIT. */",
        "#ifndef HYPERWIN_HWGL_FUNCS_H",
        "#define HYPERWIN_HWGL_FUNCS_H",
        "",
        "#include <stdint.h>",
        "",
        f"#define HWGL_SCHEMA_HASH 0x{schema_hash:08X}u",
        f"#define HWGL_FN_COUNT {len(funcs) + 1}u /* 0 = invalid, 1..{len(funcs)} */",
        "",
        "enum hwgl_func_id {",
        "    HWGL_FN_INVALID = 0,",
    ]
    for f in funcs:
        h_lines.append(f"    HWGL_FN_{f.name} = {func_ids[f.name]},")
    h_lines += [
        "};",
        "",
        "struct hwgl_func_meta {",
        "    uint32_t id;",
        "    const char *name;",
        "    uint8_t is_sync;",
        "    uint8_t is_custom;",
        "    uint8_t is_unsupported;",
        "    uint8_t pad;",
        "};",
        "",
        "static inline uint32_t hwgl_pname_count(uint32_t pname) {",
        "    switch (pname) {",
    ]
    for val, cnt in sorted(enum_counts.items()):
        if cnt > 1:
            h_lines.append(f"        case 0x{val:04X}u: return {cnt}u;")
    h_lines += [
        "        default: return 1u;",
        "    }",
        "}",
        "",
        "#endif /* HYPERWIN_HWGL_FUNCS_H */",
        "",
    ]
    (OUT_DIR / "hwgl_funcs.h").write_text("\n".join(h_lines), encoding="utf-8")

    # -----------------------------------------------------------------------
    # Shared C type typedef guard block for GL extension scalar types
    # -----------------------------------------------------------------------
    gl_typedefs = [
        "#ifndef GL_VERSION_1_5",
        "typedef ptrdiff_t GLsizeiptr;",
        "typedef ptrdiff_t GLintptr;",
        "#endif",
        "#ifndef GL_VERSION_3_2",
        "#ifndef _GL_SYNC_DEFINED",
        "typedef struct __GLsync *GLsync;",
        "#endif",
        "typedef uint64_t GLuint64;",
        "typedef int64_t GLint64;",
        "#endif",
        "#ifndef GL_ARB_shader_objects",
        "typedef char GLcharARB;",
        "typedef unsigned int GLhandleARB;",
        "#endif",
        "#ifndef GL_NV_half_float",
        "typedef unsigned short GLhalfNV;",
        "#endif",
        "#ifndef GL_EXT_timer_query",
        "typedef uint64_t GLuint64EXT;",
        "#endif",
        "#ifndef GL_OES_fixed_point",
        "typedef int32_t GLfixed;",
        "#endif",
        "#ifndef HWGL_GLCLAMPX_DEFINED",
        "#define HWGL_GLCLAMPX_DEFINED",
        "typedef int32_t GLclampx;",
        "#endif",
        "#ifndef HWGL_GLDEBUGPROC_DEFINED",
        "#define HWGL_GLDEBUGPROC_DEFINED",
        "typedef void (APIENTRY *HWGL_GLDEBUGPROC)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar *, const void *);",
        "#endif",
    ]

    # -----------------------------------------------------------------------
    # 2. hwgl_host.inc
    # -----------------------------------------------------------------------
    def c_type_clean(t: str) -> str:
        t = t.replace("GLDEBUGPROC", "HWGL_GLDEBUGPROC")
        return t

    host_lines = [
        "/* Generated by gpu/host/hwgl/gen_gl.py; DO NOT EDIT. */",
        "#ifndef APIENTRY",
        "#define APIENTRY",
        "#endif",
        *gl_typedefs,
        "",
        "static const char *const hwgl_func_names[HWGL_FN_COUNT] = {",
        "    nullptr,",
    ]
    for f in funcs:
        host_lines.append(f'    "gl{f.name}",')
    host_lines += [
        "};",
        "",
        "static const struct hwgl_func_meta hwgl_func_table[HWGL_FN_COUNT] = {",
        '    {0, nullptr, 0, 0, 1, 0},',
    ]
    for f in funcs:
        kind, specs = classified[f.name]
        has_ret = (f.return_type != "void")
        has_out = False
        if kind == "auto" and specs:
            has_out = any(sp[0].startswith("array") and sp[-1] for _, sp in specs)
        elif kind == "custom":
            has_out = has_ret or any(
                not p.type_string().startswith("const ") and p.is_pointer() for p in real_params(f)
            )
        is_sync = 1 if (has_ret or has_out or f.name in ("Finish",)) else 0
        is_cust = 1 if kind == "custom" else 0
        is_unsup = 1 if kind == "unsupported" else 0
        host_lines.append(f'    {{{func_ids[f.name]}, "gl{f.name}", {is_sync}, {is_cust}, {is_unsup}, 0}},')
    host_lines += [
        "};",
        "",
        "static bool hwgl_dispatch_call(HwGlHostCtx *_hwgl_ctx, void *const *_hwgl_procs, uint32_t _hwgl_fn_id,",
        "                               Reader &_hwgl_r, Writer &_hwgl_out, uint64_t &_hwgl_ret, bool &_hwgl_want_reply) {",
        "    _hwgl_ret = 0;",
        "    switch (_hwgl_fn_id) {",
    ]

    for f in funcs:
        kind, specs = classified[f.name]
        fid = f"HWGL_FN_{f.name}"
        if kind == "unsupported":
            host_lines += [
                f"        case {fid}:",
                "            return true;",
            ]
            continue
        if kind == "custom":
            host_lines += [
                f"        case {fid}:",
                "            return hwgl_host_custom_call(_hwgl_ctx, _hwgl_procs, _hwgl_fn_id, _hwgl_r, _hwgl_out, _hwgl_ret, _hwgl_want_reply);",
            ]
            continue

        host_lines.append(f"        case {fid}: {{")
        params_decl = ", ".join(c_type_clean(p.type_string()) for p in real_params(f)) or "void"
        ret_t = c_type_clean(f.return_type)
        host_lines.append(f"            using _hwgl_fn_t = {ret_t} (APIENTRY *)({params_decl});")
        host_lines.append(f"            auto _hwgl_fn = reinterpret_cast<_hwgl_fn_t>(_hwgl_procs[{fid}]);")

        call_args = []
        out_params = []
        for idx, (p, sp) in enumerate(specs):
            t_clean = c_type_clean(p.type_string())
            if sp[0] == "scalar":
                wire_t, orig_t = sp[1]
                host_lines.append(f"            {wire_t} _hwgl_w_{p.name} = 0; if (!_hwgl_r.read(_hwgl_w_{p.name})) return false;")
                if orig_t == "GLsync":
                    host_lines.append(f"            GLsync {p.name} = _hwgl_ctx->lookup_sync(_hwgl_w_{p.name});")
                else:
                    host_lines.append(f"            {orig_t} {p.name} = static_cast<{orig_t}>(_hwgl_w_{p.name});")
                call_args.append(p.name)
            elif sp[0] == "cstr":
                host_lines.append(f"            uint32_t _hwgl_slen_{idx} = 0; if (!_hwgl_r.read(_hwgl_slen_{idx})) return false;")
                host_lines.append(f"            {t_clean} {p.name} = nullptr;")
                host_lines.append(f"            std::string _hwgl_str_{idx};")
                host_lines.append(f"            if (_hwgl_slen_{idx} != HWGL_PTR_NULL) {{")
                host_lines.append(f"                if (_hwgl_slen_{idx} > (16u << 20)) return false;")
                host_lines.append(f"                const uint8_t *_hwgl_sp = _hwgl_r.view(align4(_hwgl_slen_{idx})); if (!_hwgl_sp) return false;")
                host_lines.append(f"                _hwgl_str_{idx}.assign(reinterpret_cast<const char *>(_hwgl_sp), _hwgl_slen_{idx});")
                host_lines.append(f"                _hwgl_str_{idx}.push_back('\\0');")
                host_lines.append(f"                {p.name} = reinterpret_cast<{t_clean}>(const_cast<char *>(_hwgl_str_{idx}.c_str()));")
                host_lines.append("            }")
                call_args.append(p.name)
            else:
                kind_arr = sp[0]
                base = sp[1]
                wire_elem_t, elem_sz = sp[2]
                arg = sp[3]
                is_out = sp[4]
                if not is_out:
                    host_lines.append(f"            uint32_t _hwgl_blen_{idx} = 0; if (!_hwgl_r.read(_hwgl_blen_{idx})) return false;")
                    host_lines.append(f"            {t_clean} {p.name} = nullptr;")
                    if elem_sz == 8 and base in ("GLintptr", "GLsizeiptr"):
                        host_lines.append(f"            std::vector<{base}> _hwgl_arr_{idx};")
                        host_lines.append(f"            if (_hwgl_blen_{idx} != HWGL_PTR_NULL) {{")
                        host_lines.append(f"                if (_hwgl_blen_{idx} > (32u << 20) || (_hwgl_blen_{idx} % 8u)) return false;")
                        host_lines.append(f"                const uint8_t *_hwgl_vp = _hwgl_r.view(align4(_hwgl_blen_{idx})); if (!_hwgl_vp) return false;")
                        host_lines.append(f"                uint32_t _hwgl_cnt = _hwgl_blen_{idx} / 8u; _hwgl_arr_{idx}.resize(_hwgl_cnt);")
                        host_lines.append(f"                for (uint32_t _hwgl_k = 0; _hwgl_k < _hwgl_cnt; _hwgl_k++) {{ int64_t _hwgl_v = 0; memcpy(&_hwgl_v, _hwgl_vp + _hwgl_k * 8u, 8); _hwgl_arr_{idx}[_hwgl_k] = static_cast<{base}>(_hwgl_v); }}")
                        host_lines.append(f"                {p.name} = _hwgl_arr_{idx}.data();")
                        host_lines.append("            }")
                    else:
                        host_lines.append(f"            if (_hwgl_blen_{idx} == HWGL_PTR_OFFSET) {{")
                        host_lines.append(f"                uint64_t _hwgl_off = 0; if (!_hwgl_r.read(_hwgl_off)) return false;")
                        host_lines.append(f"                {p.name} = reinterpret_cast<{t_clean}>(uintptr_t(_hwgl_off));")
                        host_lines.append(f"            }} else if (_hwgl_blen_{idx} != HWGL_PTR_NULL) {{")
                        host_lines.append(f"                if (_hwgl_blen_{idx} > (32u << 20)) return false;")
                        host_lines.append(f"                const uint8_t *_hwgl_vp = _hwgl_r.view(align4(_hwgl_blen_{idx})); if (!_hwgl_vp) return false;")
                        host_lines.append(f"                {p.name} = reinterpret_cast<{t_clean}>(const_cast<uint8_t *>(_hwgl_vp));")
                        host_lines.append("            }")
                    call_args.append(p.name)
                else:
                    if kind_arr == "array_fixed":
                        cnt_expr = f"{arg}ull"
                    elif kind_arr == "array_expr":
                        cnt_expr = f"(uint64_t)({arg})"
                    else:  # array_pname
                        cnt_expr = f"(uint64_t)hwgl_pname_count({arg})"
                    host_lines.append(f"            uint32_t _hwgl_want_{idx} = 0; if (!_hwgl_r.read(_hwgl_want_{idx})) return false;")
                    host_lines.append(f"            uint64_t _hwgl_ocount_{idx} = _hwgl_want_{idx} ? {cnt_expr} : 0ull;")
                    host_lines.append(f"            if (_hwgl_ocount_{idx} > (4u << 20)) return false;")
                    scratch_sz = f"std::max<uint64_t>(_hwgl_ocount_{idx}, 16ull)" if kind_arr == "array_pname" else f"_hwgl_ocount_{idx}"
                    host_lines.append(f"            std::vector<{wire_elem_t}> _hwgl_out_{idx}(_hwgl_want_{idx} ? size_t({scratch_sz}) : 0, 0);")
                    host_lines.append(f"            {t_clean} {p.name} = _hwgl_want_{idx} ? reinterpret_cast<{t_clean}>(_hwgl_out_{idx}.data()) : nullptr;")
                    call_args.append(p.name)
                    out_params.append((idx, wire_elem_t, elem_sz, p.name))

        host_lines.append("            if (_hwgl_fn) {")
        call_str = ", ".join(call_args)
        if f.return_type == "void":
            host_lines.append(f"                _hwgl_fn({call_str});")
        elif f.return_type == "GLsync":
            host_lines.append(f"                GLsync _hwgl_rval = _hwgl_fn({call_str});")
            host_lines.append("                _hwgl_ret = _hwgl_ctx->alloc_sync(_hwgl_rval);")
        elif f.return_type in ("GLint",):
            host_lines.append(f"                _hwgl_ret = static_cast<uint64_t>(static_cast<int64_t>(_hwgl_fn({call_str})));")
        else:
            host_lines.append(f"                _hwgl_ret = static_cast<uint64_t>(_hwgl_fn({call_str}));")
        host_lines.append("            }")
        for idx, wire_elem_t, elem_sz, pname in out_params:
            host_lines.append(f"            uint32_t _hwgl_ob_{idx} = _hwgl_want_{idx} ? uint32_t(_hwgl_ocount_{idx} * {elem_sz}ull) : HWGL_PTR_NULL;")
            host_lines.append(f"            _hwgl_out.write(_hwgl_ob_{idx});")
            host_lines.append(f"            if (_hwgl_want_{idx} && _hwgl_ob_{idx}) _hwgl_out.put(_hwgl_out_{idx}.data(), _hwgl_ob_{idx});")
        host_lines.append("            return true;")
        host_lines.append("        }")

    host_lines += [
        "        default:",
        "            return false;",
        "    }",
        "}",
        "",
    ]
    (OUT_DIR / "hwgl_host.inc").write_text("\n".join(host_lines), encoding="utf-8")

    # -----------------------------------------------------------------------
    # 3. hwgl_guest.inc
    # -----------------------------------------------------------------------
    guest_lines = [
        "/* Generated by gpu/host/hwgl/gen_gl.py; DO NOT EDIT. */",
        *gl_typedefs,
        "",
        "/* Internal generated stubs (only Drv* are exported from hwopengl*.dll). */",
    ]
    # Forward-declare custom handlers in hwgl_custom.h
    for f in funcs:
        kind, specs = classified[f.name]
        if kind != "custom":
            continue
        ret_t = c_type_clean(f.return_type)
        p_decls = ", ".join(f"{c_type_clean(p.type_string())} {p.name}" for p in real_params(f)) or "void"
        guest_lines.append(f"extern {ret_t} hwgl_custom_{f.name}({p_decls});")

    guest_lines.append("")
    # Canonical guest thunks: static <ret> APIENTRY hwgl_ep_<Name>(<params>)
    for f in funcs:
        kind, specs = classified[f.name]
        ret_t = c_type_clean(f.return_type)
        params = real_params(f)
        p_decls = ", ".join(f"{c_type_clean(p.type_string())} {p.name}" for p in params) or "void"
        p_names = ", ".join(p.name for p in params)
        fid = f"HWGL_FN_{f.name}"

        guest_lines.append(f"static {ret_t} APIENTRY hwgl_ep_{f.name}({p_decls}) {{")
        if kind == "unsupported":
            for p in params:
                guest_lines.append(f"    (void){p.name};")
            guest_lines.append(f'    hwgl_warn_unsupported("gl{f.name}");')
            if f.return_type != "void":
                guest_lines.append(f"    return ({ret_t})0;")
            guest_lines.append("}")
            continue
        if kind == "custom":
            if f.return_type == "void":
                guest_lines.append(f"    hwgl_custom_{f.name}({p_names});")
            else:
                guest_lines.append(f"    return hwgl_custom_{f.name}({p_names});")
            guest_lines.append("}")
            continue

        # Auto-generated marshalling!
        guest_lines.append("    HwGlContext *_hwgl_ctx = hwgl_current_ctx();")
        if f.return_type != "void":
            guest_lines.append(f"    if (!_hwgl_ctx) return ({ret_t})0;")
        else:
            guest_lines.append("    if (!_hwgl_ctx) return;")

        has_ret = (f.return_type != "void")
        has_out = any(sp[0].startswith("array") and sp[-1] for _, sp in specs)
        is_sync = has_ret or has_out

        # Encode arguments into Writer `_hwgl_w`
        guest_lines.append("    HwGlWriter _hwgl_w;")
        guest_lines.append(f"    hwgl_begin_call(_hwgl_w, _hwgl_ctx->ctx_id, {fid}, {1 if is_sync else 0});")
        out_backs = []
        for idx, (p, sp) in enumerate(specs):
            if sp[0] == "scalar":
                wire_t, orig_t = sp[1]
                if orig_t == "GLsync":
                    guest_lines.append(f"    _hwgl_w.write(uint32_t(uintptr_t({p.name})));")
                else:
                    guest_lines.append(f"    _hwgl_w.write(static_cast<{wire_t}>({p.name}));")
            elif sp[0] == "cstr":
                guest_lines.append(f"    if (!{p.name}) {{ _hwgl_w.write(uint32_t(HWGL_PTR_NULL)); }} else {{")
                guest_lines.append(f"        uint32_t _hwgl_l = uint32_t(strlen(reinterpret_cast<const char *>({p.name})));")
                guest_lines.append(f"        _hwgl_w.write(_hwgl_l); _hwgl_w.put({p.name}, _hwgl_l);")
                guest_lines.append("    }")
            else:
                kind_arr, base, (wire_elem_t, elem_sz), arg, is_out = sp
                if kind_arr == "array_fixed":
                    cnt_expr = f"{arg}ull"
                elif kind_arr == "array_expr":
                    cnt_expr = f"(uint64_t)({arg})"
                else:
                    cnt_expr = f"(uint64_t)hwgl_pname_count({arg})"
                if not is_out:
                    guest_lines.append(f"    if (!{p.name}) {{ _hwgl_w.write(uint32_t(HWGL_PTR_NULL)); }} else {{")
                    if elem_sz == 8 and base in ("GLintptr", "GLsizeiptr"):
                        guest_lines.append(f"        uint64_t _hwgl_cnt = {cnt_expr}; uint32_t _hwgl_bl = uint32_t(_hwgl_cnt * 8ull); _hwgl_w.write(_hwgl_bl);")
                        guest_lines.append(f"        for (uint64_t _hwgl_k = 0; _hwgl_k < _hwgl_cnt; _hwgl_k++) _hwgl_w.write(static_cast<int64_t>({p.name}[_hwgl_k]));")
                    else:
                        guest_lines.append(f"        uint32_t _hwgl_bl = uint32_t({cnt_expr} * {elem_sz}ull); _hwgl_w.write(_hwgl_bl);")
                        guest_lines.append(f"        if (_hwgl_bl) _hwgl_w.put({p.name}, _hwgl_bl);")
                    guest_lines.append("    }")
                else:
                    guest_lines.append(f"    uint32_t _hwgl_want_{idx} = ({p.name} != nullptr) ? 1u : 0u;")
                    guest_lines.append(f"    _hwgl_w.write(_hwgl_want_{idx});")
                    out_backs.append((idx, wire_elem_t, elem_sz, p.name, base))

        if not is_sync:
            guest_lines.append("    hwgl_send_async_call(_hwgl_ctx, _hwgl_w);")
        else:
            guest_lines.append("    uint64_t _hwgl_ret = 0; std::vector<uint8_t> _hwgl_rbuf;")
            guest_lines.append(f"    if (!hwgl_send_sync_call(_hwgl_ctx, _hwgl_w, _hwgl_ret, _hwgl_rbuf)) {{ return{f' ({ret_t})0' if has_ret else ''}; }}")
            if out_backs:
                guest_lines.append("    HwGlReader _hwgl_rr(_hwgl_rbuf.data(), _hwgl_rbuf.size());")
                for idx, wire_elem_t, elem_sz, pname, base in out_backs:
                    guest_lines.append(f"    uint32_t _hwgl_ob_{idx} = 0; if (_hwgl_rr.read(_hwgl_ob_{idx}) && _hwgl_ob_{idx} != HWGL_PTR_NULL) {{")
                    guest_lines.append(f"        const uint8_t *_hwgl_op = _hwgl_rr.view((_hwgl_ob_{idx} + 3u) & ~3u);")
                    guest_lines.append(f"        if (_hwgl_op && {pname} && _hwgl_ob_{idx}) memcpy({pname}, _hwgl_op, _hwgl_ob_{idx});")
                    guest_lines.append("    }")
            if has_ret:
                if f.return_type == "GLsync":
                    guest_lines.append("    return reinterpret_cast<GLsync>(uintptr_t(uint32_t(_hwgl_ret)));")
                elif f.return_type == "GLint":
                    guest_lines.append("    return static_cast<GLint>(static_cast<int64_t>(_hwgl_ret));")
                else:
                    guest_lines.append(f"    return static_cast<{ret_t}>(_hwgl_ret);")
        guest_lines.append("}")

    # Alias wrappers (glFooARB -> hwgl_ep_Foo)
    guest_lines.append("\n/* Alias wrappers */")
    all_entries = []  # (full_name, canonical_func_id, fn_symbol)
    for f in funcs:
        all_entries.append(("gl" + f.name, func_ids[f.name], f"hwgl_ep_{f.name}"))
        for ep in f.entry_points:
            full_ep = "gl" + ep
            if ep == f.name:
                continue
            ret_t = c_type_clean(f.return_type)
            params = real_params(f)
            p_decls = ", ".join(f"{c_type_clean(p.type_string())} {p.name}" for p in params) or "void"
            p_names = ", ".join(p.name for p in params)
            guest_lines.append(f"static {ret_t} APIENTRY hwgl_ep_{ep}({p_decls}) {{")
            if f.return_type == "void":
                guest_lines.append(f"    hwgl_ep_{f.name}({p_names});")
            else:
                guest_lines.append(f"    return hwgl_ep_{f.name}({p_names});")
            guest_lines.append("}")
            all_entries.append((full_ep, func_ids[f.name], f"hwgl_ep_{ep}"))

    for alias, canon in extra_aliases.items():
        if canon not in func_ids:
            continue
        f = next(fn for fn in funcs if fn.name == canon)
        ret_t = c_type_clean(f.return_type)
        params = real_params(f)
        p_decls = ", ".join(f"{c_type_clean(p.type_string())} {p.name}" for p in params) or "void"
        p_names = ", ".join(p.name for p in params)
        guest_lines.append(f"static {ret_t} APIENTRY hwgl_ep_{alias}({p_decls}) {{")
        if f.return_type == "void":
            guest_lines.append(f"    hwgl_ep_{canon}({p_names});")
        else:
            guest_lines.append(f"    return hwgl_ep_{canon}({p_names});")
        guest_lines.append("}")
        all_entries.append(("gl" + alias, func_ids[canon], f"hwgl_ep_{alias}"))

    # 336-entry GLCLTPROCTABLE
    guest_lines += [
        "",
        "static const GLCLTPROCTABLE hwgl_proc_table = {",
        "    OPENGL_VERSION_110_ENTRIES,",
        "    {",
    ]
    for wn in wdk_names:
        ep_suffix = wn[2:]  # strip "gl"
        guest_lines.append(
            f"        reinterpret_cast<decltype((static_cast<const GLDISPATCHTABLE *>(nullptr))->{wn})>"
            f"(reinterpret_cast<void *>(&hwgl_ep_{ep_suffix})),"
        )
    guest_lines += [
        "    },",
        "};",
        "",
        "struct HwGlGuestProc {",
        "    const char *name;",
        "    uint32_t func_id;",
        "    void *fn;",
        "};",
        "static const HwGlGuestProc hwgl_guest_procs[] = {",
    ]
    seen_ep = {}
    for name, fid, sym in sorted(all_entries, key=lambda x: x[0]):
        if name not in seen_ep:
            seen_ep[name] = (fid, sym)
            guest_lines.append(f'    {{"{name}", {fid}u, reinterpret_cast<void *>({sym})}},')
    guest_lines += [
        "};",
        f"static const size_t hwgl_guest_proc_count = {len(seen_ep)}u;",
        "",
    ]
    (OUT_DIR / "hwgl_guest.inc").write_text("\n".join(guest_lines), encoding="utf-8")

    # -----------------------------------------------------------------------
    # 4. Gladio symbol rename + lookup table (if gl_calls.c supplied)
    # -----------------------------------------------------------------------
    if GLADIO_CALLS and GLADIO_CALLS.is_file():
        src = GLADIO_CALLS.read_text(encoding="utf-8", errors="replace")
        gl_defs = sorted(set(re.findall(
            r"^(?:const\s+)?(?:GL\w+|void|int|unsigned|char)(?:\s*\*)*\s+(gl[A-Z]\w*)\s*\([^;]*\)\s*\{",
            src, re.M,
        )))
        # Also rename helper symbols shared between Winlator client src and server gladiorenderer src
        helper_renames = [
            "currentGLContext", "outputBuffer", "inputBuffer", "serverFd", "glxContexts",
            "gl_call_mutex",
            "GLBuffer_getBound", "GLBuffer_setBound", "GLBuffer_getType", "GLBuffer_mapMemory",
            "GLBuffer_delete", "GLBuffer_onDestroy", "GLBuffer_getParamsv", "flushMappedPersistentBuffers",
            "getRangeIndices", "writeUnboundVertexArrays",
            "GLVertexArrayObject_setAttribState", "GLVertexArrayObject_setBound", "GLVertexArrayObject_delete",
            "RingBuffer_write", "RingBuffer_writePacket", "RingBuffer_read", "RingBuffer_free",
            "getCachedString", "putCachedString",
        ]
        r_lines = [
            "/* Generated by gpu/host/hwgl/gen_gl.py for Gladio client TUs inside libhwgl_gladio.so. */",
            "#ifndef HYPERWIN_GLADIO_RENAME_H",
            "#define HYPERWIN_GLADIO_RENAME_H",
        ]
        for h in helper_renames:
            r_lines.append(f"#define {h} gladio_cli_{h}")
        for g in gl_defs:
            r_lines.append(f"#define {g} gladio_api_{g}")
        r_lines += ["#endif /* HYPERWIN_GLADIO_RENAME_H */", ""]
        (OUT_DIR / "gladio_rename.h").write_text("\n".join(r_lines), encoding="utf-8")

        s_lines = [
            "/* Generated by gpu/host/hwgl/gen_gl.py; DO NOT EDIT. */",
            "struct GladioApiSym { const char *name; void *fn; };",
            "#ifdef __cplusplus",
            'extern "C" {',
            "#endif",
        ]
        for g in gl_defs:
            s_lines.append(f"extern void gladio_api_{g}(void);")
        s_lines += [
            "#ifdef __cplusplus",
            "}",
            "#endif",
            "static const struct GladioApiSym gladio_api_syms[] = {",
        ]
        for g in gl_defs:
            s_lines.append(f'    {{"{g}", (void *)&gladio_api_{g}}},')
        s_lines += [
            "};",
            f"static const size_t gladio_api_sym_count = {len(gl_defs)}u;",
            "",
        ]
        (OUT_DIR / "gladio_symtab.inc").write_text("\n".join(s_lines), encoding="utf-8")

    print(
        f"gen_gl.py: {len(funcs)} canonical, {len(seen_ep)} entrypoints, "
        f"336 WDK entries, hash=0x{schema_hash:08X}"
    )


if __name__ == "__main__":
    main()
