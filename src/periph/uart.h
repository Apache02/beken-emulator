#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "core/endpoint.h"
#include "core/module.h"

namespace bk {

// Byte-oriented UART: TX bytes are handed to the endpoint in one write, 1 ms of
// device time after the first byte of a burst (like the latency timer of a USB
// serial adapter, so that "\r\n" is never split between two host reads); RX is
// a 128-byte FIFO fed from the endpoint. No baud rate, parity or framing.
class Uart : public Module {
  public:
    Uart(std::string name, const Clock &clock, Line irq);

    // Non-owning; nullptr detaches.
    void attach(ByteEndpoint *endpoint) { endpoint_ = endpoint; }
    // Called with every byte the firmware writes to the TX FIFO, at the write,
    // whether or not an endpoint is attached; empty removes it.
    void observe_tx(std::function<void(uint8_t)> observer) { tx_observer_ = std::move(observer); }

    std::string        name() const override { return name_; }
    std::vector<Range> ranges() const override {
        return {
            {"regs", 0x20}
        };
    }
    uint32_t                read(const std::string &range, uint32_t offset, uint32_t size) override;
    void                    write(const std::string &range, uint32_t offset, uint32_t size, uint32_t value) override;
    void                    tick(uint64_t now_ns) override;
    std::optional<uint64_t> next_event_ns() const override;
    void                    reset() override;

    // Hands the bytes waiting for the end of their batch to the endpoint now,
    // for when the run ends before the batch is due.
    void flush() { flush_tx(); }

  private:
    static constexpr size_t kDepth = 128;

    uint32_t raw() const;
    uint32_t fifo_status() const;
    void     refill();
    void     update_line();
    void     flush_tx();

    std::string                  name_;
    const Clock                 &clock_;
    Line                         irq_;
    ByteEndpoint                *endpoint_ = nullptr;
    std::function<void(uint8_t)> tx_observer_;
    std::deque<uint8_t>          fifo_, backlog_;
    uint32_t                     fifo_config_ = 0, int_enable_ = 0, latched_ = 0;
    std::array<uint32_t, 8>      words_{};
    uint64_t                     last_tick_ = 0;
    std::optional<uint64_t>      stop_deadline_;
    std::vector<uint8_t>         tx_;          // bytes waiting to go to the endpoint
    std::optional<uint64_t>      tx_deadline_; // when they go
};

} // namespace bk
