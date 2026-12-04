/*
 * Copyright (c) 2018 Atmosphère-NX
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stratosphere.hpp>

#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <malloc.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#include <switch.h>

extern "C" {

#include <switch/services/bsd.h>

}

#include "ldnmitm_service.hpp"
#include "lanplay_service.hpp"
#include "bsd_mitm.hpp"
#include "net_init.hpp"

namespace ams {

    namespace {

        constexpr size_t MallocBufferSize = 1_MB;
        alignas(os::MemoryPageSize) constinit u8 g_malloc_buffer[MallocBufferSize];

    }

    namespace mitm {

        const s32 ThreadPriority = 6;
        const size_t TotalThreads = 2;
        const size_t NumExtraThreads = TotalThreads - 1;
        const size_t ThreadStackSize = 0x4000;

        alignas(os::MemoryPageSize) u8 g_thread_stack[ThreadStackSize];
        os::ThreadType g_thread;

        alignas(0x40) constinit u8 g_heap_memory[128_KB];
        constinit lmem::HeapHandle g_heap_handle;
        constinit bool g_heap_initialized;
        constinit os::SdkMutex g_heap_init_mutex;

        lmem::HeapHandle GetHeapHandle()
        {
            if (AMS_UNLIKELY(!g_heap_initialized))
            {
                std::scoped_lock lk(g_heap_init_mutex);

                if (AMS_LIKELY(!g_heap_initialized))
                {
                    g_heap_handle = lmem::CreateExpHeap(g_heap_memory, sizeof(g_heap_memory), lmem::CreateOption_ThreadSafe);
                    g_heap_initialized = true;
                }
            }

            return g_heap_handle;
        }

        void *Allocate(size_t size)
        {
            return lmem::AllocateFromExpHeap(GetHeapHandle(), size);
        }

        void Deallocate(void *p, size_t size)
        {
            AMS_UNUSED(size);
            return lmem::FreeToExpHeap(GetHeapHandle(), p);
        }

        namespace {

            struct LdnMitmManagerOptions {
                static constexpr size_t PointerBufferSize = 0x1000;
                static constexpr size_t MaxDomains = 0x10;
                static constexpr size_t MaxDomainObjects = 0x100;
                static constexpr bool   CanDeferInvokeRequest = false;
                static constexpr bool   CanManageMitmServers  = true;
            };

            /* A game needs 2-3 sessions (ldn:u + ICommunication [+ client monitor]) and the
             * Tesla overlay 1 while it is shown; 3 was too few and aborted with
             * OutOfSessionMemory (0xCC0B) when the game opened local communication. */
            constexpr size_t MaxSessions = 8;

            class ServerManager final : public sf::hipc::ServerManager<1, LdnMitmManagerOptions, MaxSessions> {
                        private:
                            virtual ams::Result OnNeedsToAccept(int port_index, Server *server) override;
            };

            ServerManager g_server_manager;

            Result ServerManager::OnNeedsToAccept(int port_index, Server *server) {
                AMS_UNUSED(port_index);
                /* Acknowledge the mitm session. */
                std::shared_ptr<::Service> fsrv;
                sm::MitmProcessInfo client_info;
                server->AcknowledgeMitmSession(std::addressof(fsrv), std::addressof(client_info));
                return this->AcceptMitmImpl(server, sf::CreateSharedObjectEmplaced<mitm::ldn::ILdnMitMService, mitm::ldn::LdnMitMService>(decltype(fsrv)(fsrv), client_info), fsrv);
            }

            /* bsd:u mitm for games in internet mode (their own UDP to 10.13.0.0/16). */
            struct BsdManagerOptions {
                static constexpr size_t PointerBufferSize = 0x1000;
                static constexpr size_t MaxDomains = 0x10;
                static constexpr size_t MaxDomainObjects = 0x100;
                static constexpr bool   CanDeferInvokeRequest = false;
                static constexpr bool   CanManageMitmServers  = true;
            };
            constexpr size_t BsdMaxSessions = 32;

            class BsdServerManager final : public sf::hipc::ServerManager<1, BsdManagerOptions, BsdMaxSessions> {
                private:
                    virtual ams::Result OnNeedsToAccept(int port_index, Server *server) override;
            };

            BsdServerManager g_bsd_manager;

            Result BsdServerManager::OnNeedsToAccept(int port_index, Server *server) {
                AMS_UNUSED(port_index);
                std::shared_ptr<::Service> fsrv;
                sm::MitmProcessInfo client_info;
                server->AcknowledgeMitmSession(std::addressof(fsrv), std::addressof(client_info));
                return this->AcceptMitmImpl(server, sf::CreateSharedObjectEmplaced<mitm::bsd::IBsdMitm, mitm::bsd::BsdMitmService>(decltype(fsrv)(fsrv), client_info), fsrv);
            }

            /* One thread: with several, the real bsd service was seen closing a
             * client's sessions right after RegisterClient (switch-lan-play-nx). */
            constexpr size_t BsdThreads = 1;
            constexpr size_t BsdThreadStackSize = 0x4000;
            alignas(os::MemoryPageSize) u8 g_bsd_stacks[BsdThreads][BsdThreadStackSize];
            os::ThreadType g_bsd_threads[BsdThreads];

            void BsdLoop(void *) {
                g_bsd_manager.LoopProcess();
            }

            alignas(os::MemoryPageSize) u8 g_extra_thread_stacks[NumExtraThreads][ThreadStackSize];
            os::ThreadType g_extra_threads[NumExtraThreads];

            void LoopServerThread(void *)
            {
                g_server_manager.LoopProcess();
            }

            void ProcessForServerOnAllThreads(void *)
            {
                /* Initialize threads. */
                if constexpr (NumExtraThreads > 0)
                {
                    const s32 priority = os::GetThreadCurrentPriority(os::GetCurrentThread());
                    for (size_t i = 0; i < NumExtraThreads; i++)
                    {
                        R_ABORT_UNLESS(os::CreateThread(g_extra_threads + i, LoopServerThread, nullptr, g_extra_thread_stacks[i], ThreadStackSize, priority));
                        os::SetThreadNamePointer(g_extra_threads + i, "ldn_mitm::Thread");
                    }
                }

                /* Start extra threads. */
                if constexpr (NumExtraThreads > 0)
                {
                    for (size_t i = 0; i < NumExtraThreads; i++)
                    {
                        os::StartThread(g_extra_threads + i);
                    }
                }

                /* Loop this thread. */
                LoopServerThread(nullptr);

                /* Wait for extra threads to finish. */
                if constexpr (NumExtraThreads > 0)
                {
                    for (size_t i = 0; i < NumExtraThreads; i++)
                    {
                        os::WaitThread(g_extra_threads + i);
                    }
                }
            }
        }

    }

    namespace init {

        void InitializeSystemModule() {
            /* Initialize our connection to sm. */
            R_ABORT_UNLESS(sm::Initialize());

            /* Initialize fs. */
            fs::InitializeForSystem();
            fs::SetAllocator(mitm::Allocate, mitm::Deallocate);
            fs::SetEnabledAutoAbort(false);

            /* Mount the SD card. */
            R_ABORT_UNLESS(fs::MountSdCard("sdmc"));

            /* Initialize other services. */

            R_ABORT_UNLESS(nifmInitialize(NifmServiceType_Admin));
            /* Sockets: net_init::Start() from Main(), once lanplay.ini says on which service. */
        }

        void FinalizeSystemModule() { /* ... */ }

        void Startup() {
            /* Initialize the global malloc allocator. */
            init::InitializeAllocator(g_malloc_buffer, sizeof(g_malloc_buffer));
        }

    }

    void NORETURN Exit(int rc) {
        AMS_UNUSED(rc);
        AMS_ABORT("Exit called by immortal process");
    }

    void Main() {
        if (R_FAILED(log::Initialize())) {
            ::SetLogging(0);   /* SD problem: run without a log rather than abort */
        }
        LogFormat("main");

        constexpr sm::ServiceName MitmServiceName = sm::ServiceName::Encode("ldn:u");
        //sf::hipc::ServerManager<2, LdnMitmManagerOptions, 3> server_manager;
        R_ABORT_UNLESS((mitm::g_server_manager.RegisterMitmServer<mitm::ldn::LdnMitMService>(0, MitmServiceName)));
        LogFormat("registered");

        /* Load lanplay.ini (the tunnel starts on demand, once sockets are up). */
        mitm::ldn::lanplay::Initialize();

        /* Game sockets: intercept bsd:u (decided per game launch in BsdMitmService::ShouldMitm).
         * Only for mode=internet at boot: otherwise bsd:u is left to tailscale-nx (homebrew,
         * Moonlight); sm allows one mitm per service. Changing mode needs a reboot for this. */
        if (mitm::ldn::lanplay::BootMode() == LP_MODE_INTERNET) {
            if (const Result rc = mitm::g_bsd_manager.RegisterMitmServer<mitm::bsd::BsdMitmService>(0, sm::ServiceName::Encode("bsd:u")); R_SUCCEEDED(rc)) {
                for (size_t i = 0; i < mitm::BsdThreads; i++) {
                    R_ABORT_UNLESS(os::CreateThread(&mitm::g_bsd_threads[i], mitm::BsdLoop, nullptr, mitm::g_bsd_stacks[i], mitm::BsdThreadStackSize, mitm::ThreadPriority));
                    os::SetThreadNamePointer(&mitm::g_bsd_threads[i], "ldn_mitm::Bsd");
                    os::StartThread(&mitm::g_bsd_threads[i]);
                }
                mitm::ldn::lanplay::SetBsdMitmRegistered();
                LogFormat("bsd:u mitm registered");
            } else {
                LogFormat("bsd:u mitm NOT registered rc=%x", rc.GetValue());
            }
        } else {
            LogFormat("bsd:u mitm skipped (mode is not internet at boot; reboot after switching to internet)");
        }

        /* Our own sockets: bsd:u now, or bsd:s once tailscale-nx hooks it (lanplay.ini bsd=). */
        mitm::net_init::Start(mitm::ldn::lanplay::BsdSystemWanted());

        R_ABORT_UNLESS(os::CreateThread(
            &mitm::g_thread,
            mitm::ProcessForServerOnAllThreads,
            nullptr,
            mitm::g_thread_stack,
            mitm::ThreadStackSize,
            mitm::ThreadPriority));

        os::SetThreadNamePointer(&mitm::g_thread, "ldn_mitm::MainThread");
        os::StartThread(&mitm::g_thread);

        os::WaitThread(&mitm::g_thread);
    }

}

void *operator new(size_t size)
{
    return ams::mitm::Allocate(size);
}

void *operator new(size_t size, const std::nothrow_t &)
{
    return ams::mitm::Allocate(size);
}

void operator delete(void *p)
{
    return ams::mitm::Deallocate(p, 0);
}

void operator delete(void *p, size_t size)
{
    return ams::mitm::Deallocate(p, size);
}

void *operator new[](size_t size)
{
    return ams::mitm::Allocate(size);
}

void *operator new[](size_t size, const std::nothrow_t &)
{
    return ams::mitm::Allocate(size);
}

void operator delete[](void *p)
{
    return ams::mitm::Deallocate(p, 0);
}

void operator delete[](void *p, size_t size)
{
    return ams::mitm::Deallocate(p, size);
}
