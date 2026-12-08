# Differentiated Services Code Point (DSCP) for Cast Streaming

This document describes how to use Differentiated Services Code Point (DSCP)
support in the Open Screen Library.

## Overview

DSCP is a mechanism for classifying network traffic to provide Quality of
Service (QoS). By marking packets with a DSCP value, network routers can
prioritize traffic, which is useful for latency-sensitive applications like
video streaming.

The Open Screen Library supports setting DSCP values on RTP and RTCP packets for
Cast Streaming sessions. Every stream is marked with `AF41`, including in
audio-only sessions. [RFC 8837](https://datatracker.ietf.org/doc/html/rfc8837)
suggests `EF` for audio, but Wi-Fi maps `EF` to the voice access category,
which costs much more airtime on busy networks. Cast Streaming almost always
runs over Wi-Fi, so libcast uses `AF41` everywhere.

DSCP may improve performance in some network environments, as long as the DSCP
field is not stripped by the operating system or router. This is in line with
other network streaming implementations, like WebRTC's
[RTCRtpEncodingParameters](https://www.w3.org/TR/webrtc/#dom-rtcrtpencodingparameters)
concept of `priority` and `networkPriority`.

DSCP support in libcast is part of a larger effort to prioritize Cast traffic
on congested networks and improve performance even in the worst conditions
for streaming.

## How to Enable DSCP

DSCP is disabled by default. To enable it, set `enable_dscp` to `true` in the
session configuration.

- **Sender:** Set `enable_dscp` in `SenderSession::Configuration`.
- **Receiver:** Set `enable_dscp` in `ReceiverConstraints`.

When `enable_dscp` is enabled on the sender, it includes `receiverRtcpDscp` in
the `OFFER`. By default (`SenderSession::DscpMarking::kRequireReceiverSupport`),
the sender only sets DSCP on its own socket if the receiver confirms every
selected stream in `receiverRtcpDscp` in its `ANSWER`.

Because `receiverRtcpDscp` only describes the receiver's RTCP packets and most
receivers do not set it, a sender can set
`dscp_marking = SenderSession::DscpMarking::kAlways` to mark its own RTP packets
as soon as the `ANSWER` arrives, even if the receiver did not confirm DSCP.
`SenderSession::ConfiguredSenders` reports `receiver_supports_dscp` and the
applied `dscp_mode` so embedders can observe what was negotiated and marked.

## Setting DSCP Values

The `UdpSocket::SetDscp()` method is used to set the DSCP value for a socket. It
takes a `DscpMode` enum value, backed by a `uint8_t` that is valid for values
of 0-63.

```cpp
void UdpSocket::SetDscp(DscpMode mode));
```

While any valid 6-bit integer can be passed by using a `static_cast`, the
`UdpSocket::DscpMode` enum in `platform/api/udp_socket.h` provides a convenient
way to use some of the more common DSCP values:

```cpp
enum class UdpSocket::DscpMode : uint8_t {
  kBestEffort = 0,
  kAF11 = 10,
  // ...
  kEF = 46
};

// Example usage:
// Non-standard DSCP value.
socket->SetDscp(static_cast<UdpSocket::DscpMode>(55));

// Standard value.
socket->SetDscp(UdpSocket::DscpMode::kEF);
```

`SetDscp()` is best-effort. If the platform rejects the value (for example, if
`setsockopt()` fails), the socket stays open and keeps sending packets without
the DSCP marking, and `UdpSocket::Client::OnError()` is not called.
