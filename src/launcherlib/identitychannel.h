#ifndef IDENTITYCHANNEL_H
#define IDENTITYCHANNEL_H

#include <string>

namespace IdentityChannel {

// Claim a system reporting endpoint before accepting invoker input.
void captureFromStdin();

// Report the opened application and consume the child copy of the endpoint.
bool publish(const std::string &path, std::string *error);


}

#endif
