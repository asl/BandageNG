add_library(llvmSupport STATIC
  Support/Error.cpp
  Support/ErrorHandling.cpp
  Support/FormatVariadic.cpp
  Support/MemAlloc.cpp
  Support/NativeFormatting.cpp  
  Support/SmallVector.cpp
  Support/StringRef.cpp  
  Support/Twine.cpp
  Support/raw_ostream.cpp
  Support/raw_os_ostream.cpp
)
target_include_directories(llvmSupport PUBLIC "${PROJECT_SOURCE_DIR}/thirdparty")
