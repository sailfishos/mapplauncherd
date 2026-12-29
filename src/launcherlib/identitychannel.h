#ifndef IDENTITYCHANNEL_H
#define IDENTITYCHANNEL_H

#include <string>

namespace IdentityChannel {

// Claim a system reporting endpoint before accepting invoker input.
void captureFromStdin();

// Scope the configuration directory to synchronous and asynchronous preload.
void beginPreload();
void endPreload();

// Report the opened application and consume the child copy of the endpoint.
void publish(const std::string &path);

}

#endif
