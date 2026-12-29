add_executable(lime-qa main.cpp)
target_link_libraries(lime-qa PRIVATE lime_core Threads::Threads)

if (WIN32)
    # The core HTTP service uses the Windows certificate store with web services disabled.
    target_link_libraries(lime-qa PRIVATE crypt32)
endif()

if (WIN32 AND ENABLE_OPENGL)
    target_sources(lime-qa PRIVATE wgl_pbuffer.cpp wgl_pbuffer.h)
    target_link_libraries(lime-qa PRIVATE glad gdi32 opengl32 user32)
endif()

if (MINGW)
    target_link_options(lime-qa PRIVATE -municode)
endif()
