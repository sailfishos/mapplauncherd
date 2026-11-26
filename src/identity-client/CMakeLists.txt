add_executable(booster-identity-client client.cpp)
install(TARGETS booster-identity-client DESTINATION ${CMAKE_INSTALL_FULL_LIBEXECDIR}/mapplauncherd)
