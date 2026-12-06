# miniz hardcodes /Zi; sccache needs debug info in each .obj, not a shared PDB.
file(READ CMakeLists.txt original)
string(REPLACE " /Zi " " /Z7 " patched "${original}")
if (NOT patched STREQUAL original)
    file(WRITE CMakeLists.txt "${patched}")
endif ()
