/* SPDX-License-Identifier: GPL-2.0-only */
#include "net_init.hpp"
#include "debug.hpp"
#include "lanplay_service.hpp"
#include <atomic>

extern "C" {
#include <switch/services/bsd.h>
}

namespace ams::mitm::net_init {

    namespace {

        consteval size_t GetLibnxBsdTransferMemorySize(const ::SocketInitConfig *config) {
            const u32 tcp_tx_buf_max_size = config->tcp_tx_buf_max_size != 0 ? config->tcp_tx_buf_max_size : config->tcp_tx_buf_size;
            const u32 tcp_rx_buf_max_size = config->tcp_rx_buf_max_size != 0 ? config->tcp_rx_buf_max_size : config->tcp_rx_buf_size;
            const u32 sum = tcp_tx_buf_max_size + tcp_rx_buf_max_size + config->udp_tx_buf_size + config->udp_rx_buf_size;

            return config->sb_efficiency * util::AlignUp(sum, os::MemoryPageSize);
        }

        constexpr const ::SocketInitConfig LibnxSocketInitConfig = {
            .tcp_tx_buf_size = 0x800,
            .tcp_rx_buf_size = 0x1000,
            .tcp_tx_buf_max_size = 0x2000,
            .tcp_rx_buf_max_size = 0x2000,

            .udp_tx_buf_size = 0x4000,
            .udp_rx_buf_size = 0x8000,

            .sb_efficiency = 4,

            /* ldn worker + lan-play tunnel + lan-play info + IPC threads may block in bsd at the same time. */
            .num_bsd_sessions = 6,
            .bsd_service_type = BsdServiceType_User,
        };

        /* On bsd:s every session also counts against tailscale-nx's bsd:s server (16, shared with sys-ftpd). */
        constexpr u32 SystemBsdSessions = 4;

        alignas(os::MemoryPageSize) constinit u8 g_socket_tmem_buffer[GetLibnxBsdTransferMemorySize(std::addressof(LibnxSocketInitConfig))];

        constexpr const ::BsdInitConfig LibnxBsdInitConfig = {
            .version             = 1,

            .tmem_buffer         = g_socket_tmem_buffer,
            .tmem_buffer_size    = sizeof(g_socket_tmem_buffer),

            .tcp_tx_buf_size     = LibnxSocketInitConfig.tcp_tx_buf_size,
            .tcp_rx_buf_size     = LibnxSocketInitConfig.tcp_rx_buf_size,
            .tcp_tx_buf_max_size = LibnxSocketInitConfig.tcp_tx_buf_max_size,
            .tcp_rx_buf_max_size = LibnxSocketInitConfig.tcp_rx_buf_max_size,

            .udp_tx_buf_size     = LibnxSocketInitConfig.udp_tx_buf_size,
            .udp_rx_buf_size     = LibnxSocketInitConfig.udp_rx_buf_size,

            .sb_efficiency       = LibnxSocketInitConfig.sb_efficiency,
        };

        constexpr u64 PollMs    = 500;
        constexpr u64 TimeoutMs = 120 * 1000;

        constinit std::atomic<bool> g_ready{false};
        constinit std::atomic<bool> g_system{false};

        os::ThreadType g_thread;
        alignas(os::ThreadStackAlignment) constinit u8 g_thread_stack[0x3000];

        Result Open(u32 sessions, u32 service_type) {
            ::SocketInitConfig config = LibnxSocketInitConfig;
            config.num_bsd_sessions = sessions;
            config.bsd_service_type = static_cast<BsdServiceType>(service_type);
            R_TRY(bsdInitialize(&LibnxBsdInitConfig, sessions, service_type));
            if (const Result rc = socketInitialize(&config); R_FAILED(rc)) {
                bsdExit();
                return rc;
            }
            R_SUCCEED();
        }

        void Done(bool system) {
            g_system = system;
            g_ready = true;
            ldn::lanplay::OnNetReady();   /* the tunnel may start now */
        }

        void WaitForTailscale(void *) {
            constexpr sm::ServiceName BsdS = sm::ServiceName::Encode("bsd:s");
            bool has = false;
            u64 waited = 0;
            for (; waited < TimeoutMs; waited += PollMs) {
                if (R_SUCCEEDED(sm::mitm::HasMitm(std::addressof(has), BsdS)) && has) {
                    break;
                }
                os::SleepThread(TimeSpan::FromMilliSeconds(PollMs));
            }
            if (has) {
                const Result rc = Open(SystemBsdSessions, BsdServiceType_System);
                if (R_SUCCEEDED(rc)) {
                    LogFormat("net: sockets on bsd:s (%u sessions), bsd:s mitm found after %u ms", SystemBsdSessions, static_cast<u32>(waited));
                    Done(true);
                    return;
                }
                LogFormat("net: bsd:s init failed rc=%x, falling back to bsd:u", rc.GetValue());
            } else {
                LogFormat("net: no bsd:s mitm after %u s (tailscale-nx with mitm=...,ldn not up?), falling back to bsd:u", static_cast<u32>(TimeoutMs / 1000));
            }
            const Result rc = Open(LibnxSocketInitConfig.num_bsd_sessions, BsdServiceType_User);
            R_ABORT_UNLESS(rc);
            LogFormat("net: sockets on bsd:u (fallback): a tailnet server is unreachable until reboot");
            Done(false);
        }

    }

    void Start(bool system) {
        if (!system) {
            R_ABORT_UNLESS(Open(LibnxSocketInitConfig.num_bsd_sessions, LibnxSocketInitConfig.bsd_service_type));
            LogFormat("net: sockets on bsd:u");
            Done(false);
            return;
        }
        LogFormat("net: bsd=system: waiting for a bsd:s mitm (tailscale-nx)");
        R_ABORT_UNLESS(os::CreateThread(std::addressof(g_thread), WaitForTailscale, nullptr, g_thread_stack, sizeof(g_thread_stack), 0x1F, 3));
        os::SetThreadNamePointer(std::addressof(g_thread), "ldn_mitm::NetInit");
        os::StartThread(std::addressof(g_thread));
    }

    bool Ready() {
        return g_ready.load(std::memory_order_acquire);
    }

    bool Wait(u64 timeout_ms) {
        for (u64 waited = 0; !Ready(); waited += 50) {
            if (waited >= timeout_ms) {
                return false;
            }
            os::SleepThread(TimeSpan::FromMilliSeconds(50));
        }
        return true;
    }

    bool OnSystem() {
        return g_system.load(std::memory_order_relaxed);
    }

}
