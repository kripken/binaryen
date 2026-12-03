set(binaryen_llvm_SOURCES
  BinaryenToLLVM.cpp
  LLVMBridge.cpp
  LLVMOptimizer.cpp
  LLVMToBinaryen.cpp
)

add_library(binaryen_llvm SHARED ${binaryen_llvm_SOURCES})
target_compile_features(binaryen_llvm PRIVATE cxx_std_20)
target_include_directories(binaryen_llvm PRIVATE
  ${PROJECT_SOURCE_DIR}/src
  ${PROJECT_BINARY_DIR}
)
target_include_directories(binaryen_llvm SYSTEM PRIVATE
  ${LLVM_INCLUDE_DIRS}
)
target_link_libraries(binaryen_llvm PRIVATE LLVM)

if(APPLE)
  target_link_options(binaryen_llvm PRIVATE "-undefined" "dynamic_lookup")
elseif(UNIX)
  # binaryen_llvm is linked by libbinaryen and calls Binaryen IR builders
  # defined in libbinaryen; allow those symbols to resolve against libbinaryen
  # at runtime rather than requiring a circular link dependency.
  target_link_options(binaryen_llvm PRIVATE "-Wl,--unresolved-symbols=ignore-in-object-files")
endif()

if(UNIX AND NOT APPLE)
  set_target_properties(binaryen_llvm PROPERTIES
    BUILD_WITH_INSTALL_RPATH ON
    INSTALL_RPATH "\$ORIGIN:${LLVM_LIBRARY_DIRS}"
  )
elseif(APPLE)
  set_target_properties(binaryen_llvm PROPERTIES
    BUILD_WITH_INSTALL_RPATH ON
    INSTALL_RPATH "@loader_path:${LLVM_LIBRARY_DIRS}"
  )
endif()

install(TARGETS binaryen_llvm
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
