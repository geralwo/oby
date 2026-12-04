#!/usr/bin/env python3
"""Generate self-contained Oby C bindings from a header; never emit C code.
Author dependency: pip install libclang==18.1.1 (or a compatible clang.cindex).
"""
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys

class Unsupported(ValueError): pass

def oby_string(value):
    # Oby uses \xNN, not JSON's \uNNNN; dollars must not start interpolation.
    escaped=[]
    for c in value:
        if c in '\\"$': escaped.append('\\'+c)
        elif ord(c)<32 or ord(c)==127: escaped.append(f'\\x{ord(c):02x}')
        else: escaped.append(c)
    return '"'+''.join(escaped)+'"'

def generate(args):
    if args.clang_python_path: sys.path.insert(0, str(Path(args.clang_python_path).resolve()))
    try:
        from clang import cindex as ci
    except ImportError as exc:
        raise Unsupported('header generation requires clang.cindex; install libclang==18.1.1 in your author Python environment') from exc
    header=Path(args.header).resolve()
    hints=json.loads(Path(args.hints).read_text()) if args.hints else {}
    if set(hints)-{'functions'}: raise Unsupported('unknown hints fields')
    overrides=hints.get('functions',{})
    clang_args=['-x','c','-std=c17','-target',args.target,*args.clang_arg]
    # Standalone libclang wheels do not ship Clang resource headers. On Linux,
    # GCC supplies compatible stddef/stdint headers for the native target.
    if platform.system() == 'Linux' and args.target == native_target() and shutil.which('gcc'):
        include=subprocess.check_output(['gcc','-print-file-name=include'],text=True).strip()
        clang_args += ['-isystem',include]
    tu=ci.Index.create().parse(str(header),args=clang_args)
    errors=[str(d) for d in tu.diagnostics if d.severity >= ci.Diagnostic.Error]
    if errors: raise Unsupported('\n'.join(errors))
    own=[c for c in tu.cursor.get_children() if c.location.file and Path(c.location.file.name).resolve()==header]
    records={}
    for c in tu.cursor.get_children():
        if c.kind == ci.CursorKind.TYPEDEF_DECL:
            t=c.underlying_typedef_type.get_canonical()
            if t.kind in {ci.TypeKind.RECORD,ci.TypeKind.ENUM}: records.setdefault(t.get_declaration().get_usr(),c.spelling)
    layouts={}; declarations=[]; visiting=set(); arrays={}; incomplete={}; enums={}
    reserved={'ref','struct','move','use','extern','return','if','else','for','while','switch','case','self','break','continue','null','true','false','void','bool','CVaList','cfunc','int','int8','uint16','uint','int64','uint64','byte','float','double','String'}
    def ident(name):
        if name == 'Callback' and not args.namespace:
            raise Unsupported('C name Callback collides with the prelude; use --namespace')
        if not re.fullmatch(r'[A-Za-z_][A-Za-z_0-9]*',name) or name in reserved:
            raise Unsupported(f'C name {name!r} requires an explicit naming adaptation')
        return name
    def char_pointer(t):
        t=t.get_canonical()
        return t.kind == ci.TypeKind.POINTER and t.get_pointee().get_canonical().kind in {ci.TypeKind.CHAR_S,ci.TypeKind.CHAR_U,ci.TypeKind.SCHAR,ci.TypeKind.UCHAR}
    def type_name(t):
        canonical=t.get_canonical()
        if t.get_align()>0 and canonical.get_align()>0 and t.get_align()!=canonical.get_align():
            raise Unsupported('explicitly aligned typedefs require an adapter')
        t=canonical; k=t.kind; size=t.get_size()
        if k == ci.TypeKind.VOID: return 'void'
        if k == ci.TypeKind.BOOL and size == 1 and t.get_align() == 1: return 'bool'
        if k in {ci.TypeKind.UCHAR,ci.TypeKind.CHAR_U} and size == 1: return 'byte'
        if k in {ci.TypeKind.SCHAR,ci.TypeKind.CHAR_S} and size == 1: return 'int8'
        if k == ci.TypeKind.USHORT and size == 2 and t.get_align() == 2: return 'uint16'
        if k in {ci.TypeKind.INT,ci.TypeKind.LONG,ci.TypeKind.LONGLONG} and size in (4,8): return 'int' if size == 4 else 'int64'
        if k in {ci.TypeKind.UINT,ci.TypeKind.ULONG,ci.TypeKind.ULONGLONG} and size in (4,8): return 'uint' if size == 4 else 'uint64'
        if k == ci.TypeKind.FLOAT and size == 4: return 'float'
        if k == ci.TypeKind.DOUBLE and size == 8: return 'double'
        if k == ci.TypeKind.ENUM:
            if args.legacy_manifest: raise Unsupported('C enums require source C declarations')
            decl=t.get_declaration();key=decl.get_usr();name=ident(records.get(key,decl.spelling))
            if key not in enums:
                underlying=type_name(decl.enum_type)
                values=[f'    {ident(item.spelling)} = {underlying}({item.enum_value})' for item in decl.get_children() if item.kind == ci.CursorKind.ENUM_CONSTANT_DECL]
                if not values: raise Unsupported('enum has no available members')
                enums[key]=name;declarations.append(name+' := enum {\n'+',\n'.join(values)+'\n}')
            return name
        if k == ci.TypeKind.CONSTANTARRAY:
            count=t.element_count; element=t.element_type.get_canonical()
            if count <= 0 or count > 16384 or size <= 0:
                raise Unsupported('inline array length exceeds the supported storage budget')
            # Plain char arrays are byte storage (names, text, file buffers),
            # independent of the target's signed interpretation of scalar char.
            name='byte' if element.kind in {ci.TypeKind.CHAR_S,ci.TypeKind.CHAR_U} and element.get_size()==1 else type_name(element)
            if size != count*element.get_size() or t.get_align()!=element.get_align():
                raise Unsupported('non-natural inline array layout')
            identity=(t.spelling, size, t.get_align())
            if identity in arrays: return arrays[identity]
            suffix=hashlib.sha256(repr(identity).encode()).hexdigest()[:16]
            alias='CArray_'+suffix
            if alias in layouts or alias in {c.spelling for c in own}:
                raise Unsupported('generated inline array name collides with a C declaration')
            arrays[identity]=alias
            layouts[alias]={'size':size,'alignment':t.get_align(),
                'fields':[{'type':name,'offset':i*element.get_size()} for i in range(count)]}
            declarations.append(f'{alias} := struct {name}[{count}]')
            return alias
        if k == ci.TypeKind.POINTER:
            inner=t.get_pointee().get_canonical()
            if inner.kind == ci.TypeKind.RECORD and inner.get_declaration().spelling == '__va_list_tag':
                return 'CVaList'
            if inner.kind == ci.TypeKind.FUNCTIONNOPROTO:
                raise Unsupported('C function pointers require a complete prototype')
            if inner.kind == ci.TypeKind.FUNCTIONPROTO:
                if args.legacy_manifest: raise Unsupported("callbacks require source C declarations")
                if inner.is_function_variadic(): raise Unsupported('variadic callback pointers require C varargs support')
                if cc(inner) not in (0,1): raise Unsupported('non-default callback calling convention')
                arguments=list(inner.argument_types())
                if len(arguments)>64: raise Unsupported('callback argument count exceeds 64')
                return 'cfunc<('+', '.join(type_name(a) for a in arguments)+') -> '+type_name(inner.get_result())+'>'
            if inner.kind in {ci.TypeKind.CHAR_S,ci.TypeKind.CHAR_U}: return 'ref<byte>'
            if inner.kind == ci.TypeKind.RECORD:
                declaration=inner.get_declaration(); key=declaration.get_usr()
                if inner.get_size() < 0:
                    if args.legacy_manifest: return 'ref<void>'
                    if key not in incomplete:
                        name=ident(records.get(key,declaration.spelling))
                        if name in layouts or name in incomplete.values(): raise Unsupported('incomplete type name collision')
                        incomplete[key]=name; declarations.append('type '+name)
                    return 'ref<'+incomplete[key]+'>'
                if key in visiting: return 'ref<void>'
            return 'ref<'+type_name(inner)+'>'
        if k == ci.TypeKind.RECORD:
            decl=t.get_declaration(); key=decl.get_usr()
            if decl.spelling == '__va_list_tag': raise Unsupported('va_list storage must be borrowed through CVaList')
            name=ident(records.get(key,decl.spelling))
            if name in layouts: return name
            if key in visiting: raise Unsupported('recursive value layout')
            if decl.kind != ci.CursorKind.STRUCT_DECL: raise Unsupported('unions require an adapter')
            if any(c.kind in {ci.CursorKind.PACKED_ATTR,ci.CursorKind.ALIGNED_ATTR} for c in decl.get_children()):
                raise Unsupported('packed/explicitly aligned structs require an adapter')
            if size <= 0: raise Unsupported(f'{name} is incomplete')
            visiting.add(key); fields=[]; lines=[]; natural_size=0; natural_align=1
            for f in decl.get_children():
                if f.kind != ci.CursorKind.FIELD_DECL: continue
                if f.is_bitfield() or f.get_field_offsetof() < 0 or f.get_field_offsetof()%8: raise Unsupported('bitfields require an adapter')
                ft=type_name(f.type); fname=ident(f.spelling)
                alignment=f.type.get_align(); width=f.type.get_size()
                if alignment<=0 or width<=0: raise Unsupported('unsupported field layout')
                natural_size=(natural_size+alignment-1)//alignment*alignment
                if natural_size!=f.get_field_offsetof()//8: raise Unsupported('non-natural struct layout requires an adapter')
                natural_size+=width; natural_align=max(natural_align,alignment)
                fields.append({'type':ft,'offset':f.get_field_offsetof()//8})
                lines.append(f'    {ft} {fname}')
            if not fields: raise Unsupported('empty structs require an adapter')
            if (natural_size+natural_align-1)//natural_align*natural_align!=size or t.get_align()!=natural_align:
                raise Unsupported('non-natural struct alignment requires an adapter')
            visiting.remove(key)
            layouts[name]={'size':size,'alignment':t.get_align(),'fields':fields}
            declarations.append(name+' := struct {\n'+'\n'.join(lines)+'\n}')
            return name
        raise Unsupported(f'unsupported C type {t.spelling!r}; use an explicit adapter')
    cc=ci.conf.lib.clang_getFunctionTypeCallingConv
    cc.argtypes=[ci.Type]; cc.restype=ctypes.c_uint
    # Explicit selections may name declarations from this header's includes,
    # such as libclang's CXString functions. Default generation stays main-file only.
    candidates=list(tu.cursor.get_children()) if args.function else own
    all_functions=[]; seen_functions=set()
    for cursor in candidates:
        if cursor.kind == ci.CursorKind.FUNCTION_DECL and cursor.spelling not in seen_functions:
            all_functions.append(cursor);seen_functions.add(cursor.spelling)
    available={c.spelling for c in all_functions}
    if (set(args.function)|set(args.exclude))-available: raise Unsupported('function selection names are missing from the header')
    functions=[c for c in all_functions if c.spelling.startswith(args.prefix) and
               (not args.function or c.spelling in args.function) and c.spelling not in args.exclude]
    if not functions: raise Unsupported('no selected C functions')
    names={f.spelling for f in functions}
    if set(overrides)-names: raise Unsupported('hints refer to unselected or missing functions: '+', '.join(sorted(set(overrides)-names)))
    if not args.legacy_manifest:
        lines=[]; aliases=[]
        for f in functions:
            try:
                if f.storage_class == ci.StorageClass.STATIC or f.is_definition(): raise Unsupported('inline/static definitions are not exported C functions')
                if cc(f.type) not in (0,1): raise Unsupported('non-default calling conventions require an adapter')
                hint=overrides.get(f.spelling,{})
                if set(hint)-{'alias'}:
                    raise Unsupported('self-contained bindings use actual C types; convert Strings with to_cstr() and manage buffers/resources explicitly (or select --legacy-manifest for old conversion hints)')
                symbol=ident(f.spelling)
                params=[type_name(t)+' '+ident(p.spelling or f'arg{i}') for i,(p,t) in enumerate(zip(f.get_arguments(), f.type.get_canonical().argument_types()))]
                if f.type.is_function_variadic(): params.append('...')
                result=type_name(f.result_type)
                lines.append('    '+symbol+'('+', '.join(params)+')'+(' -> '+result if result!='void' else ''))
                alias=ident(hint.get('alias',args.native_prefix+symbol))
                if alias!=symbol: aliases.append(alias+' := '+symbol)
            except Unsupported as exc: raise Unsupported(f'{f.spelling}: {exc}') from exc
        # A record may have several public typedef names (e.g. Vector4 and
        # Quaternion). Preserve one layout and expose the other names as true
        # type aliases, keeping assignment compatibility and C ABI identity.
        for declaration in own:
            if declaration.kind != ci.CursorKind.TYPEDEF_DECL: continue
            canonical=declaration.underlying_typedef_type.get_canonical()
            if canonical.kind == ci.TypeKind.POINTER:
                # Emit public callback typedef names only when the selected
                # declarations actually use that signature.
                try: pointer=type_name(canonical)
                except Unsupported: continue
                if any(pointer in line for line in lines) or any(pointer in line for line in declarations):
                    alias=ident(declaration.spelling)
                    if alias in layouts or alias in names: raise Unsupported(f'typedef {alias!r} collides with an emitted declaration')
                    declarations.append(f'type {alias} = {pointer}')
                continue
            if canonical.kind not in {ci.TypeKind.RECORD,ci.TypeKind.ENUM}: continue
            primary=records.get(canonical.get_declaration().get_usr())
            if (primary not in layouts and primary not in incomplete.values() and primary not in enums.values()) or declaration.spelling == primary: continue
            alias=ident(declaration.spelling)
            if alias in layouts or alias in names:
                raise Unsupported(f'typedef {alias!r} collides with an emitted declaration')
            declarations.append(f'type {alias} = {primary}')
        library=Path(args.library).resolve()
        if not library.is_file(): raise Unsupported('compiled library does not exist')
        if library.suffix.lower() in {'.a','.lib'}: raise Unsupported('libffi bindings require a shared library, not a static archive')
        output=Path(args.output).resolve()
        destination=output/'lib'/library.name
        if destination.exists() and destination.read_bytes()!=library.read_bytes(): raise Unsupported('output library differs; choose a fresh output directory')
        if args.namespace:
            namespace=ident(args.namespace)
            if len(namespace)==1 and namespace.isupper():
                raise Unsupported('single uppercase namespace names are reserved for type parameters')
            body='\n\n'.join(declarations+['\n'.join(line[4:] for line in lines)])
            indented='\n'.join('    '+line if line else '' for line in body.splitlines())
            block=namespace+' := extern "C" '+oby_string('lib/'+library.name)+' {\n'+indented+'\n}'
            declarations=[]
            aliases=[namespace+'::'+line.replace(' := ', ' := '+namespace+'::', 1) for line in aliases]
        else:
            block='extern "C" '+oby_string('lib/'+library.name)+' {\n'+'\n'.join(lines)+'\n}'
        note='// C bool uses the native Oby bool type.\n' if any(f.result_type.get_canonical().kind == ci.TypeKind.BOOL for f in functions) else ''
        text='// Generated from '+header.name+' for '+args.target+'; raw pointers require explicit lifetimes and release.\n'+note+'\n\n'.join(declarations+[block]+aliases)+'\n'
        destination.parent.mkdir(parents=True,exist_ok=True)
        if destination!=library: shutil.copy2(library,destination)
        (output/'bindings.oby').write_text(text)
        print(output/'bindings.oby')
        return
    exports=[]; source=[]
    for f in functions:
        try:
            if f.storage_class == ci.StorageClass.STATIC or f.is_definition(): raise Unsupported('inline/static definitions are not exported C functions')
            if f.type.is_function_variadic(): raise Unsupported('variadic functions require an adapter')
            if cc(f.type) not in (0,1): raise Unsupported('non-default calling conventions require an adapter')
            hint=overrides.get(f.spelling,{})
            if set(hint)-{'parameters','buffers','result','release','alias','borrowed_result'}: raise Unsupported('unknown function hint')
            parameters=list(f.get_arguments()); canonical_parameters=list(f.type.get_canonical().argument_types()); public=[]; abi=[]; i=0
            param_hints=hint.get('parameters',{}); buffers=hint.get('buffers',{})
            if (set(param_hints)|set(buffers))-{p.spelling for p in parameters}: raise Unsupported('unknown parameter hint')
            if set(param_hints)&set(buffers): raise Unsupported('conflicting parameter/buffer hints')
            while i < len(parameters):
                param=parameters[i]; original=canonical_parameters[i]
                if param.spelling in buffers:
                    b=buffers[param.spelling]
                    if set(b)-{'length','access'}: raise Unsupported('unknown buffer hint')
                    if original.kind != ci.TypeKind.POINTER or original.get_pointee().get_canonical().kind != ci.TypeKind.UCHAR:
                        raise Unsupported('buffer hints require unsigned char pointers')
                    if i+1 >= len(parameters) or parameters[i+1].spelling != b['length'] or type_name(parameters[i+1].type) != ('uint64' if original.get_size()==8 else 'uint'):
                        raise Unsupported('buffer must be followed immediately by its size_t-compatible unsigned length')
                    access=b.get('access','read')
                    if access not in ('read','write') or (access=='write' and original.get_pointee().is_const_qualified()): raise Unsupported('invalid buffer access')
                    if parameters[i+1].spelling in param_hints or parameters[i+1].spelling in buffers: raise Unsupported('length parameter is consumed by buffer hint')
                    kind='byte[]'; abi.append({'type':kind,'access':access}); i+=2
                else:
                    kind=param_hints.get(param.spelling)
                    if kind is not None:
                        if kind != 'String' or not char_pointer(original) or not original.get_pointee().is_const_qualified():
                            raise Unsupported('String input requires const char pointer storage')
                    else: kind=type_name(original)
                    abi.append(kind); i+=1
                public.append((kind, ident(param.spelling or f'arg{len(public)}')))
            result=hint.get('result')
            if result is not None:
                if result != 'String' or not char_pointer(f.result_type): raise Unsupported('String result requires a C character pointer')
                if not f.result_type.get_canonical().get_pointee().is_const_qualified() and not hint.get('release') and not hint.get('borrowed_result'):
                    raise Unsupported('mutable C string result needs a release hint or borrowed_result:true')
            else: result=type_name(f.result_type)
            name=ident(args.native_prefix+f.spelling); alias=ident(hint.get('alias',f.spelling))
            export={'name':name,'symbol':f.spelling,'signature':'('+', '.join(t for t,_ in public)+') -> '+result,
                    'parameters':abi,'result':result,'borrows_arguments':True,'returns_owned':result=='String'}
            if hint.get('release'):
                if result != 'String': raise Unsupported('release hint requires String result')
                release=hint['release']; rel=next((x for x in all_functions if x.spelling==release.get('symbol')),None)
                if not rel or set(release)-{'symbol','context'} or rel.result_type.get_canonical().kind != ci.TypeKind.VOID or cc(rel.type) not in (0,1) or rel.type.is_function_variadic() or rel.storage_class == ci.StorageClass.STATIC or rel.is_definition():
                    raise Unsupported('invalid release function')
                rp=list(rel.get_arguments()); context=release.get('context'); expected=1 if context is None else 2
                if len(rp)!=expected or rp[-1].type.get_canonical().kind!=ci.TypeKind.POINTER: raise Unsupported('release function must accept returned pointer')
                if context is not None:
                    if not isinstance(context,int) or isinstance(context,bool) or not 0<=context<len(public) or not public[context][0].startswith('ref<') or type_name(rp[0].type)!=public[context][0]:
                        raise Unsupported('release context must refer to a matching pointer parameter')
                export['release']=release
            source.append(alias+' := extern '+name+'('+', '.join(t+' '+n for t,n in public)+')'+(' -> '+result if result!='void' else ''))
            exports.append(export)
        except Unsupported as exc: raise Unsupported(f'{f.spelling}: {exc}') from exc
    if len({x['name'] for x in exports})!=len(exports): raise Unsupported('duplicate native names')
    if len({line.split(' :=')[0] for line in source})!=len(source): raise Unsupported('duplicate public aliases')
    library=Path(args.library).resolve()
    if not library.is_file(): raise Unsupported('compiled library does not exist')
    if library.suffix.lower() in {'.a','.lib'}: raise Unsupported('libffi packages require a shared library, not a static archive')
    output=Path(args.output).resolve(); (output/'lib').mkdir(parents=True,exist_ok=True)
    library_name='lib/'+library.name
    manifest={'schema':1,'sdk':1,'backend':'libffi','id':args.id,'version':args.version,'target':args.target,
              'source':'bindings.oby','library':library_name,'files':[],'types':layouts,'exports':exports}
    # Complete validation precedes writes; never overwrite a different upstream binary.
    destination=output/library_name
    if destination.exists() and destination.read_bytes()!=library.read_bytes(): raise Unsupported('output library differs; choose a fresh output directory/version')
    if destination!=library: shutil.copy2(library,destination)
    (output/'bindings.oby').write_text('// Generated from '+header.name+'; raw handles require explicit release.\n'+'\n\n'.join(declarations+source)+'\n')
    (output/'package.json').write_text(json.dumps(manifest,indent=2)+'\n')
    print(output/'package.json')

def native_target():
    machine={'AMD64':'x86_64','arm64':'aarch64'}.get(platform.machine(),platform.machine())
    if platform.system()=='Linux': return machine+'-linux-gnu'
    if platform.system()=='Windows': return machine+'-windows-msvc'
    return machine+'-unknown'

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    for name in ['header','library','output']: parser.add_argument('--'+name,required=True)
    parser.add_argument('--id',default='library');parser.add_argument('--version',default='1.0.0')
    parser.add_argument('--legacy-manifest',action='store_true',help='emit the old project/package JSON format and conversion hints')
    parser.add_argument('--namespace',help='put generated types and functions inside a named extern block')
    parser.add_argument('--prefix',default='');parser.add_argument('--native-prefix',default='')
    parser.add_argument('--function',action='append',default=[]);parser.add_argument('--exclude',action='append',default=[])
    parser.add_argument('--target',default=native_target());parser.add_argument('--hints')
    parser.add_argument('--clang-arg',action='append',default=[]);parser.add_argument('--clang-python-path',default=os.environ.get('OBY_LIBCLANG_PYTHON_PATH') or (str(Path(__file__).resolve().parent.parent/'build/native-tools') if (Path(__file__).resolve().parent.parent/'build/native-tools/clang').is_dir() else None))
    args=parser.parse_args()
    if args.namespace and args.legacy_manifest: parser.error("--namespace requires self-contained bindings")
    if not re.fullmatch(r'[A-Za-z0-9_-]{1,128}',args.id) or not re.fullmatch(r'[A-Za-z0-9_-][A-Za-z0-9_.-]{0,127}',args.version): parser.error('invalid package ID/version')
    try: generate(args)
    except (Unsupported,OSError,ValueError,KeyError,TypeError) as exc: parser.exit(1,'binding generation failed: '+str(exc)+'\n')

if __name__=='__main__': main()
