/*
 * ldn_mitm's own sockets (lan-play tunnel, server probe, LAN mode).
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * bsd=user: bsd:u, set up at once (as before).
 * bsd=system (or auto with a 100.64.0.0/10 server): bsd:s, so tailscale-nx
 * (mitm=...,ldn) can carry them over the tailnet. sm only sends sessions
 * opened after a MITM exists through it, and we must never be restarted (we
 * own MITMs), so a thread waits for tailscale-nx's bsd:s MITM before opening
 * them, falling back to bsd:u after about two minutes.
 */
#pragma once
#include <stratosphere.hpp>

namespace ams::mitm::net_init {

    /* Call once from Main(), after our MITMs are registered. */
    void Start(bool system);

    /* Sockets may be used. */
    bool Ready();
    /* Waits up to timeout_ms for Ready(). */
    bool Wait(u64 timeout_ms);
    /* The sockets are on bsd:s. */
    bool OnSystem();

}
