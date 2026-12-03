file(GLOB wasm_HEADERS ../*.h)
set(wasm_SOURCES
  literal.cpp
  parsing.cpp
  source-map.cpp
  wasm.cpp
  wasm-binary.cpp
  wasm-debug.cpp
  wasm-emscripten.cpp
  wasm-io.cpp
  wasm-ir-builder.cpp
  wasm-stack.cpp
  wasm-stack-opts.cpp
  wasm-type.cpp
  wasm-type-shape.cpp
  wasm-validator.cpp
  ${wasm_HEADERS}
)
target_sources(binaryen PRIVATE ${wasm_SOURCES})
if(BUILD_LLVM_DWARF AND UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
  set_source_files_properties(wasm-debug.cpp PROPERTIES COMPILE_OPTIONS "-fvisibility-inlines-hidden")
endif()
