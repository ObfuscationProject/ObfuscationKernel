#pragma once

#include "ok/core/types.hpp"

namespace ok::arch::x86
{
// Only early boot borrows the 8259 pair to deliver the PIT alone.
class EntryPicMasks
{
public:
    EntryPicMasks(bool routed, auto read, auto write)
        : borrowed_(!routed)
    {
        if (borrowed_)
        {
            master_ = read(0x21);
            slave_ = read(0xa1);
            write(0x21, 0xfe);
            write(0xa1, 0xff);
        }
    }

    void restore(auto write) const
    {
        if (borrowed_)
        {
            write(0x21, master_);
            write(0xa1, slave_);
        }
    }

private:
    bool borrowed_;
    u8 master_{}, slave_{};
};
} // namespace ok::arch::x86
