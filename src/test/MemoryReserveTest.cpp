/* Test for the memory reserved for the read and write buffer
   Copyright (C) 2018-2026 Adam Leszczynski (aleszczynski@bersler.com)

This file is part of OpenLogReplicator.

This program is free software: you can redistribute it and/or
modify it under the terms of the GNU Affero General Public License as
published by the Free Software Foundation, either version 3 of the
License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU Affero General Public License for more details.

You should have received a copy of the GNU Affero General Public
License along with this program; see the file LICENSE;
If not, see <http://www.gnu.org/licenses/>. */


#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../common/Ctx.h"
#include "../common/MemoryManager.h"
#include "../common/Thread.h"
#include "../common/types/Xid.h"

// A module below its reserved minimum got a chunk without a check that the pool had a free one. The pool starts with min-mb and grows on demand, so
// with write-buffer-min-mb above min-mb the free list ran empty, the counter underflowed and the builder got an invalid pointer (ERROR 10014 in
// Builder::builderRotate, VIVU, 2026-12-15).
using namespace OpenLogReplicator;

namespace {
    int failures = 0;

    void check(const std::string& name, bool ok) {
        if (!ok) {
            std::cerr << "FAIL " << name << "\n";
            ++failures;
        } else
            std::cout << "ok   " << name << "\n";
    }

    class TestThread final : public Thread {
    public:
        explicit TestThread(Ctx* newCtx): Thread(newCtx, "test") {}
        void run() override {}
        std::string getName() const override { return "test"; }
    };

    struct Config {
        uint64_t min;
        uint64_t max;
        uint64_t readMin;
        uint64_t swap;
        uint64_t unswap;
        uint64_t writeMax;
        uint64_t writeMin;
    };

    // As dev on 2026-12-15, when it crashed
    constexpr Config DEV{64, 8192, 4, 6144, 4, 6144, 1024};

    // Keeps track of the chunks handed out: each has to be writable and not handed out already
    class Pool {
    public:
        Ctx ctx;
        TestThread thread{&ctx};
        std::map<uint8_t*, Ctx::MEMORY> held;
        bool valid{true};

        explicit Pool(const Config& c) {
            ctx.initialize(c.min, c.max, 128, c.readMin, c.swap, c.unswap, c.writeMax, c.writeMin);
        }

        ~Pool() {
            for (const auto& [chunk, module]: held)
                ctx.freeMemoryChunk(&thread, module, chunk);
        }

        Pool(const Pool&) = delete;
        Pool& operator=(const Pool&) = delete;

        void take(Ctx::MEMORY module, uint64_t mb, bool swap = false) {
            for (uint64_t i = 0; i < mb / Ctx::MEMORY_CHUNK_SIZE_MB && valid; ++i)
                hold(module, ctx.getMemoryChunk(&thread, module, swap));
        }

        // The module gets no chunk until enough chunks of wakeModule are freed
        bool waits(Ctx::MEMORY module, Ctx::MEMORY wakeModule, bool swap = false) {
            auto waiter = std::async(std::launch::async, [this, module, swap] {
                TestThread other(&ctx);
                return ctx.getMemoryChunk(&other, module, swap);
            });
            const bool waited = waiter.wait_for(std::chrono::milliseconds(300)) == std::future_status::timeout;
            while (waiter.wait_for(std::chrono::milliseconds(waited ? 50 : 0)) == std::future_status::timeout) {
                auto it = held.begin();
                while (it != held.end() && it->second != wakeModule)
                    ++it;
                if (it == held.end()) {
                    std::cerr << "FAIL the waiting module is not woken by freed chunks\n";
                    std::_Exit(1);
                }
                ctx.freeMemoryChunk(&thread, wakeModule, it->first);
                held.erase(it);
            }
            hold(module, waiter.get());
            return waited;
        }

    private:
        void hold(Ctx::MEMORY module, uint8_t* chunk) {
            if (chunk == nullptr || !held.emplace(chunk, module).second) {
                valid = false;
                return;
            }
            chunk[0] = 1;
            chunk[Ctx::MEMORY_CHUNK_SIZE - 1] = 1;
        }
    };

    // A transaction larger than the pool is swapped out, then read back while the builder fills its buffer and releases it when it is full, as when
    // the client confirms. Returns false if a chunk comes back with other content.
    bool swappedTransaction(const Config& c, uint64_t transactionMb, const std::string& swapPath) {
        Ctx ctx;
        TestThread parser(&ctx);
        ctx.parserThread = &parser;
        ctx.initialize(c.min, c.max, 128, c.readMin, c.swap, c.unswap, c.writeMax, c.writeMin);
        MemoryManager manager(&ctx, "test-memory-manager", swapPath);
        manager.initialize();
        std::thread managerThread([&manager] { manager.run(); });

        const Xid xid(1, 2, 3);
        const uint64_t chunks = transactionMb / Ctx::MEMORY_CHUNK_SIZE_MB;
        ctx.swappedMemoryInit(&parser, xid);
        for (uint64_t i = 0; i < chunks; ++i)
            *reinterpret_cast<uint64_t*>(ctx.swappedMemoryGrow(&parser, xid)) = i + 1;
        const bool swapped = ctx.swappedMB > 0;

        bool ok = true;
        std::vector<uint8_t*> output;
        ctx.swappedMemoryFlush(&parser, xid);
        for (uint64_t i = 0; i < chunks; ++i) {
            const uint8_t* chunk = ctx.swappedMemoryGet(&parser, xid, static_cast<int64_t>(i));
            if (chunk == nullptr || *reinterpret_cast<const uint64_t*>(chunk) != i + 1)
                ok = false;

            uint8_t* const buffer = ctx.getMemoryChunk(&parser, Ctx::MEMORY::BUILDER);
            buffer[0] = 1;
            output.push_back(buffer);
            if (output.size() == c.writeMin / Ctx::MEMORY_CHUNK_SIZE_MB) {
                for (auto* full: output)
                    ctx.freeMemoryChunk(&parser, Ctx::MEMORY::BUILDER, full);
                output.clear();
            }
            ctx.swappedMemoryRelease(&parser, xid, static_cast<int64_t>(i));
        }
        for (auto* rest: output)
            ctx.freeMemoryChunk(&parser, Ctx::MEMORY::BUILDER, rest);
        ctx.swappedMemoryRemove(&parser, xid);

        ctx.stopSoft();
        ctx.replicatorFinished = true;
        manager.wakeUp();
        managerThread.join();
        return ok && swapped;
    }

    bool finishes(const Config& c, uint64_t transactionMb, const std::string& swapPath) {
        auto run = std::async(std::launch::async, [&] { return swappedTransaction(c, transactionMb, swapPath); });
        if (run.wait_for(std::chrono::seconds(120)) != std::future_status::ready) {
            std::cerr << "FAIL the swapped transaction does not finish\n";
            std::_Exit(1);
        }
        return run.get();
    }
}

int main() {
    // A module waiting for memory that never comes must fail the test, not hang it
    alarm(300);
    std::cout << std::unitbuf;

    {
        // The pool is at min-mb and all of it in use
        Pool pool({16, 256, 4, 192, 4, 128, 64});
        pool.take(Ctx::MEMORY::TRANSACTIONS, 16);
        pool.take(Ctx::MEMORY::BUILDER, 64);
        pool.take(Ctx::MEMORY::READER, 4);
        check("no free chunk: the reserve is allocated on demand", pool.valid);
    }

    {
        Pool pool(DEV);
        pool.take(Ctx::MEMORY::TRANSACTIONS, 8192 - 1024 - 4 - 4);
        check("min-mb 64, write-buffer-min-mb 1024: transactions leave the reserve",
              pool.waits(Ctx::MEMORY::TRANSACTIONS, Ctx::MEMORY::TRANSACTIONS) && pool.valid);
        pool.take(Ctx::MEMORY::TRANSACTIONS, 4, true);
        check("swapped data read back gets the unswap buffer", pool.valid);
        pool.take(Ctx::MEMORY::BUILDER, 1024);
        pool.take(Ctx::MEMORY::READER, 4);
        check("the builder and the reader get their whole reserve from a full pool", pool.valid);
        check("the pool is at max-mb", pool.ctx.getAllocatedMemory() == 8192);
        check("above its minimum the builder waits at max-mb", pool.waits(Ctx::MEMORY::BUILDER, Ctx::MEMORY::TRANSACTIONS) && pool.valid);
    }

    {
        Pool pool(DEV);
        pool.take(Ctx::MEMORY::TRANSACTIONS, 6140);
        check("write-buffer-min-mb 1024 of 8192: no swapping below swap-mb", pool.ctx.nothingToSwap(&pool.thread));
        pool.take(Ctx::MEMORY::TRANSACTIONS, 4);
        check("write-buffer-min-mb 1024 of 8192: swapping from swap-mb", !pool.ctx.nothingToSwap(&pool.thread));
    }

    {
        // 88 MB are left for transactions, swap-mb is 192
        Pool pool({16, 256, 4, 192, 4, 192, 160});
        pool.take(Ctx::MEMORY::TRANSACTIONS, 40);
        check("large reserve: no swapping with memory left", pool.ctx.nothingToSwap(&pool.thread));
        pool.take(Ctx::MEMORY::TRANSACTIONS, 40);
        check("large reserve: swapping starts before the parser has to wait", !pool.ctx.nothingToSwap(&pool.thread));
    }

    {
        Pool pool({16, 64, 4, 0, 0, 32, 4});
        pool.take(Ctx::MEMORY::TRANSACTIONS, 56);
        check("swapping disabled: never anything to swap", pool.ctx.nothingToSwap(&pool.thread));
    }

    char pattern[] = "/tmp/olr-memory-reserve-XXXXXX";
    const char* created = mkdtemp(pattern);
    if (created == nullptr) {
        std::cerr << "FAIL mkdtemp\n";
        return 1;
    }
    const std::string swapPath(created);
    check("swapped transaction, write buffer reserve above min-mb", finishes({16, 256, 4, 192, 4, 128, 32}, 600, swapPath));
    check("swapped transaction, write buffer reserve is half of max-mb", finishes({16, 256, 4, 192, 4, 192, 128}, 600, swapPath));
    check("swapped transaction, default reserve", finishes({32, 128, 4, 96, 4, 128, 4}, 300, swapPath));
    std::filesystem::remove_all(swapPath);

    if (failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "all checks passed\n";
    return 0;
}
