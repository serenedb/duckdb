add_library_unity(
  duckdb_formats
  OBJECT
  arrow_ipc.cpp
  block_codecs.cpp
  copy_encoding.cpp
  copy_fields.cpp
  copy_file_writer.cpp
  copy_from.cpp
  copy_options.cpp
  csv_encoder.cpp
  csv_grammar.cpp
  csv_scan.cpp
  csv_sniff.cpp
  json_ranges.cpp
  pushed_filters.cpp
  range_lines.cpp
  raw_predicates.cpp
  row_input.cpp
  row_lexer.cpp
  row_ranges.cpp
  text_rows.cpp
  utf8_validation.cpp
  value_codecs.cpp
  value_parsers.cpp)
add_library(duckdb_formats_avx512 OBJECT row_lexer_avx512.cpp)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64" AND NOT MSVC)
  set_source_files_properties(
    row_lexer_avx512.cpp
    PROPERTIES
      COMPILE_OPTIONS
      "-mavx512f;-mavx512bw;-mavx512dq;-mavx512vl;-mavx512vbmi2;-mavx512vpopcntdq;-mvpclmulqdq;-mpclmul;-mbmi;-mbmi2;-mlzcnt;-mpopcnt"
  )
endif()
set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:duckdb_formats>
    $<TARGET_OBJECTS:duckdb_formats_avx512>
    PARENT_SCOPE)
