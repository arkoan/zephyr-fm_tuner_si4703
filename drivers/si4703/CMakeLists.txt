target_sources_ifdef(CONFIG_SI4703 app PRIVATE si4703.c)
target_include_directories(app PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
