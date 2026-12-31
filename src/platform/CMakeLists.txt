# The macOS side: event tap, NSWorkspace, SkyLight lookups.
add_library(ssg_platform access_view.mm accessibility.mm event_tap.cpp highlight.mm spaces.cpp status.mm windows.mm workspace.mm)
target_compile_options(ssg_platform PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
target_link_libraries(ssg_platform PUBLIC ssg_core PRIVATE ssg_options "-framework AppKit"
                                   "-framework ApplicationServices" "-framework Carbon" "-framework QuartzCore")
