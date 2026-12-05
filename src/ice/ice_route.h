/*
 * @Author: DI JUNKUN
 * @Date: 2026-12-05
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _ICE_ROUTE_H_
#define _ICE_ROUTE_H_

struct sockaddr;

namespace minirtc {

// Query the OS route from the selected ICE source to its peer. Unknown routes
// keep the normal pacer settings.
bool IsOnLinkIceRoute(const sockaddr& local, const sockaddr& remote);

}  // namespace minirtc

#endif
