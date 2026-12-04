#include <clang-c/Index.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
static unsigned count;
static enum CXChildVisitResult visit(CXCursor cursor, CXCursor parent, CXClientData data) {
    (void)parent;(void)data;
    if(!clang_Location_isFromMainFile(clang_getCursorLocation(cursor))) return CXChildVisit_Continue;
    CXString name=clang_getCursorSpelling(cursor),spelling=clang_getTypeSpelling(clang_getCursorType(cursor));
    CXType canonical=clang_getCanonicalType(clang_getCursorType(cursor));
    printf("cursor %d %s %s %lld %lld %lld %d\n",(int)clang_getCursorKind(cursor),clang_getCString(name),clang_getCString(spelling),
        clang_Type_getSizeOf(canonical),clang_Type_getAlignOf(canonical),clang_Cursor_getOffsetOfField(cursor),clang_Cursor_getNumArguments(cursor));
    if(clang_getCursorKind(cursor)==CXCursor_FunctionDecl) {
        CXString result=clang_getTypeSpelling(clang_getCursorResultType(cursor));
        printf("result %s\n",clang_getCString(result));clang_disposeString(result);
        int argc=clang_Cursor_getNumArguments(cursor);
        for(int i=0;i<argc;i++) {
            CXCursor argument=clang_Cursor_getArgument(cursor,(unsigned)i);
            CXString text=clang_getTypeSpelling(clang_getCursorType(argument));
            printf("argument %d %s\n",i,clang_getCString(text));clang_disposeString(text);
        }
    }
    clang_disposeString(spelling);clang_disposeString(name);count++;
    return CXChildVisit_Recurse;
}
int main(int argc,char **argv) {
    if(argc!=2) return 2;
    printf("CXCursor %zu %zu %zu %zu %zu\n",sizeof(CXCursor),_Alignof(CXCursor),offsetof(CXCursor,kind),offsetof(CXCursor,xdata),offsetof(CXCursor,data));
    printf("CXType %zu %zu %zu %zu\n",sizeof(CXType),_Alignof(CXType),offsetof(CXType,kind),offsetof(CXType,data));
    printf("CXString %zu %zu %zu %zu\n",sizeof(CXString),_Alignof(CXString),offsetof(CXString,data),offsetof(CXString,private_flags));
    printf("CXSourceLocation %zu %zu %zu %zu\n",sizeof(CXSourceLocation),_Alignof(CXSourceLocation),offsetof(CXSourceLocation,ptr_data),offsetof(CXSourceLocation,int_data));
    printf("CXChildVisitResult %zu %zu %d %d %d\n",sizeof(enum CXChildVisitResult),_Alignof(enum CXChildVisitResult),CXChildVisit_Break,CXChildVisit_Continue,CXChildVisit_Recurse);
    CXIndex index=clang_createIndex(0,0);
    if(!index) return 3;
    const char *arguments[]={"-x","c","-std=c17","-target","x86_64-pc-linux-gnu"};
    CXTranslationUnit unit=clang_parseTranslationUnit(index,argv[1],arguments,5,NULL,0,CXTranslationUnit_None);
    if(!unit) { clang_disposeIndex(index);return 4; }
    for(unsigned i=0;i<clang_getNumDiagnostics(unit);i++) {
        CXDiagnostic diagnostic=clang_getDiagnostic(unit,i);
        if(clang_getDiagnosticSeverity(diagnostic)>=CXDiagnostic_Error) {
            clang_disposeDiagnostic(diagnostic);clang_disposeTranslationUnit(unit);clang_disposeIndex(index);return 5;
        }
        clang_disposeDiagnostic(diagnostic);
    }
    clang_visitChildren(clang_getTranslationUnitCursor(unit),visit,NULL);
    printf("visited %u\n",count);
    clang_disposeTranslationUnit(unit);clang_disposeIndex(index);
    return count ? 0 : 6;
}
