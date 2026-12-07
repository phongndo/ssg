# The macOS side: event tap, NSWorkspace, SkyLight lookups.
add_library(ssg_platform event_tap.cpp spaces.cpp windows.mm workspace.mm)
target_compile_options(ssg_platform PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
target_link_libraries(ssg_platform PUBLIC ssg_core PRIVATE ssg_options "-framework AppKit"
                                   "-framework ApplicationServices" "-framework Carbon")
