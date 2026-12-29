# Sub build: invoker
add_subdirectory(invoker)

# Sub build: launcher library
add_subdirectory(launcherlib)

# Sub build: generic booster plugin
add_subdirectory(booster-generic)

# Sub build: single-instance binary / library
add_subdirectory(single-instance)


add_subdirectory(identity-client)
add_subdirectory(identity-writer)

add_library(mapplauncherdidentity STATIC common/identitylookup.cpp)
set_target_properties(mapplauncherdidentity PROPERTIES POSITION_INDEPENDENT_CODE ON)
install(TARGETS mapplauncherdidentity ARCHIVE DESTINATION ${CMAKE_INSTALL_FULL_LIBDIR})
install(FILES common/identitylookup.h DESTINATION ${CMAKE_INSTALL_FULL_INCLUDEDIR}/mapplauncherd)
