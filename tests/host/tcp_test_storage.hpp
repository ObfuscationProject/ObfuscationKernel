#pragma once
#include <ok/net/native_tcp_stream.hpp>

#include <cstdlib>

// Models without boot RAM still exercise the table's demand allocation path.
struct HostedTcpStorage
{
    explicit HostedTcpStorage(ok::net::NativeTcpStreamService& service)
    {
        static Allocator allocator;
        if (!service.endpoints().attach_storage(allocator))
        {
            std::abort();
        }
    }

    struct Allocator
    {
        ok::Result<void*> allocate(ok::usize size, ok::memory::ChargeAccount& account)
        {
            if (auto status = account.charge(size); !status)
            {
                return status;
            }
            if (auto* ptr = std::malloc(size))
            {
                return ptr;
            }
            account.uncharge(size);
            return ok::Status::no_memory("TCP test storage exhausted");
        }

        ok::Status release(void* ptr, ok::usize size, ok::memory::ChargeAccount& account)
        {
            std::free(ptr);
            return account.uncharge(size) ? ok::Status{} : ok::Status::fault();
        }
    };
};
