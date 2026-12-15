# Writes the text file INPUT as a C++ array NAME of string literals in OUTPUT, each short enough for every compiler
# (MSVC takes 16 KB in one literal). The reader joins them.
file(READ "${INPUT}" text)
string(LENGTH "${text}" length)
set(out "// Generated from ${INPUT_NAME}. Do not edit.\nstatic const char* const ${NAME}[] = {\n")
set(at 0)
while(at LESS length)
    string(SUBSTRING "${text}" ${at} 8000 piece)
    string(LENGTH "${piece}" n)
    math(EXPR at "${at} + ${n}")
    string(APPEND out "R\"~~~~(${piece})~~~~\",\n")
endwhile()
string(APPEND out "};\n")
file(WRITE "${OUTPUT}" "${out}")
