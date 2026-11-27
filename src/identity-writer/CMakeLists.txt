add_executable(booster-identity-writer writer.cpp)
install(TARGETS booster-identity-writer DESTINATION ${CMAKE_INSTALL_FULL_LIBEXECDIR}/mapplauncherd)
