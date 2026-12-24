// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PLATFORM_IMPL_SOCKET_TYPES_H_
#define PLATFORM_IMPL_SOCKET_TYPES_H_

// Names the OS-specific socket classes that the OS-neutral parts of the
// standalone platform implementation (PlatformClientImpl, UdpSocketReader,
// TlsDataRouter, and the TLS connection classes) are built on. Headers can
// include this file to refer to the types; source files must also include the
// matching OS-specific header to use them.

namespace openscreen {

class SocketHandleWaiterPosix;
class StreamSocketPosix;
class UdpSocketPosix;

using SocketHandleWaiterImpl = SocketHandleWaiterPosix;
using StreamSocketImpl = StreamSocketPosix;
using UdpSocketImpl = UdpSocketPosix;

}  // namespace openscreen

#endif  // PLATFORM_IMPL_SOCKET_TYPES_H_
