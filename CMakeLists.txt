cmake_minimum_required(VERSION 3.20)
project(dicom_relay LANGUAGES CXX)
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
add_executable(dicom_relay relay.cpp)
target_compile_features(dicom_relay PRIVATE cxx_std_17)
if(MSVC)
set(DCMTK_ROOT "C:/local/dcmtk-3.6.8" CACHE PATH "DCMTK Windows distribution")
target_include_directories(dicom_relay PRIVATE "${DCMTK_ROOT}/vs2022/include")
foreach(lib dcmnet dcmdata oflog ofstd oficonv)
  target_link_libraries(dicom_relay PRIVATE
    optimized "${DCMTK_ROOT}/vs2022/lib64-MT/${lib}.lib"
    debug "${DCMTK_ROOT}/vs2022/lib64-MTd/${lib}.lib")
endforeach()
target_link_libraries(dicom_relay PRIVATE
  optimized "${DCMTK_ROOT}/support-mt/zlib-1.3/lib/zlib_o.lib"
  debug "${DCMTK_ROOT}/support-mt/zlib-1.3/lib/zlib_d.lib"
  ws2_32 netapi32 iphlpapi advapi32)
else()
  find_package(DCMTK REQUIRED)
  if(TARGET DCMTK::dcmnet)
    target_link_libraries(dicom_relay PRIVATE DCMTK::dcmnet DCMTK::dcmdata)
  else()
    target_include_directories(dicom_relay PRIVATE ${DCMTK_INCLUDE_DIRS})
    target_link_libraries(dicom_relay PRIVATE ${DCMTK_LIBRARIES})
  endif()
endif()
