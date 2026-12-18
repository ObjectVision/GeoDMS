# GeoDmsRun - command-line runner executable
add_executable(GeoDmsRun src/MainRun.cpp)

target_include_directories(GeoDmsRun PRIVATE src)

target_link_libraries(GeoDmsRun PRIVATE
    DmRtc DmStx DmStg DmClc DmGeo
)

if(WIN32)
    set_target_properties(GeoDmsRun PROPERTIES WIN32_EXECUTABLE FALSE)
    # Embed the UTF-8 active-code-page manifest (process ACP = UTF-8). See res/utf8.manifest.
    target_sources(GeoDmsRun PRIVATE ${CMAKE_SOURCE_DIR}/res/utf8.manifest)
    # Match the msbuild build's stack-reserve setting (DmsDef.props sets
    # StackReserveSize=67108864 / 64 MB). Iterated calculation steps can
    # produce thousands-deep AST/rewrite chains in SubstituteExpr_impl and
    # ApplyTopEnv (Lispeval); until those are iterative (tasks C1b, H1,
    # H3) the MSVC 1 MB default overflows. See also #1102.
    # The 1 MB initial commit (#1269) is what lets a thread throw at a commit
    # limit: stack growth is commit charge too, and at 8 KB the exception
    # dispatcher's first fresh page was refused (STATUS_STACK_OVERFLOW).
    target_link_options(GeoDmsRun PRIVATE "/STACK:67108864,1048576")
endif()
# On Linux the main thread grows up to the soft RLIMIT_STACK, which main() raises to 64 MB
# (RaiseMainThreadStackLimit, PLN-A03). No linker option is used for it: according to the glibc
# source, glibc takes the stack sizes from RLIMIT_STACK and reads only the flags of PT_GNU_STACK,
# not the size that -z stack-size writes there.
