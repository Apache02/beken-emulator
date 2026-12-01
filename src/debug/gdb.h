#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <tuple>

#include "core/machine.h"
#include "debug/debugger.h"

namespace bk {

// The GDB remote protocol of a stopped machine, without the transport: takes
// a packet's payload and gives the reply, or the action that ends the stop.
//
// The target is described as an ARM core (org.gnu.gdb.arm.core: r0-r12, sp,
// lr, pc, then cpsr as register 16), so gdb uses no FPA registers. Memory is
// read as a bus master reads it (RAM and the flash window; peripheral
// registers are not read, since reading some of them has effects) and written
// to RAM only. Breakpoints (Z0, Z1) are the CPU's, watchpoints (Z2 write, Z3
// read, Z4 access) the debugger's. `monitor report` gives the stop report,
// `monitor time` the device time.
class GdbSession {
  public:
    enum class Action { Reply, Continue, Step, Kill, Detach };
    struct Result {
        Action      action;
        std::string reply; // for Reply (may be empty: not supported)
    };
    // Why the machine stopped, for the stop reply.
    enum class Stop { Start, Interrupt, Step, Condition, Exited };

    // `report` gives the text of `monitor report`.
    GdbSession(Machine &machine, Debugger &debugger, std::function<std::string()> report);

    Result handle(const std::string &packet);
    // The stop reply for a stop of kind `why` (T05 with swbreak or a watch
    // address when a breakpoint or watchpoint stopped the machine, T02 for an
    // interrupt, W00 when the program ended); also what `?` answers from now on.
    std::string stop_reply(Stop why);
    // The last stop reply, which `?` answers.
    const std::string &last_reply() const { return last_stop_; }

  private:
    std::string read_registers();
    bool        write_registers(const std::string &hex);
    std::string read_register(unsigned n);
    bool        write_register(unsigned n, uint32_t value);
    std::string read_memory(const std::string &args);
    std::string write_memory(const std::string &args);
    std::string point(const std::string &packet, bool insert);
    std::string monitor(const std::string &hex);
    std::string features(const std::string &args);

    Machine                                            &machine_;
    Debugger                                           &debugger_;
    std::function<std::string()>                        report_;
    std::string                                         last_stop_ = "S05";
    std::map<std::tuple<char, uint32_t, uint32_t>, int> watchpoints_; // (type, addr, len) -> id
};

// A GDB remote protocol server on a TCP port, for one client at a time.
class GdbServer {
  public:
    // Listens on host:port (port 0 picks one). Throws std::runtime_error.
    GdbServer(const std::string &host, uint16_t port);
    ~GdbServer();
    GdbServer(const GdbServer &)            = delete;
    GdbServer &operator=(const GdbServer &) = delete;

    uint16_t port() const { return port_; }
    bool     connected() const { return client_ >= 0; }

    // Does not block. Accepts a waiting client; returns true when a client has
    // just connected or asked for an interrupt (Ctrl-C), that is when the
    // machine should stop for it.
    bool poll();
    // Blocks until a client connects; false when a signal came first.
    bool accept_client();
    // Blocks: answers packets until the client continues, steps, kills or
    // detaches, or goes away or a signal comes (then Detach).
    GdbSession::Action serve(GdbSession &session);
    // Sends a packet (a stop reply); nothing when no client is connected.
    void send(const std::string &payload);
    void disconnect();

  private:
    // The next packet's payload, or nothing when the client went away. A
    // Ctrl-C outside a packet is returned as "\x03".
    std::optional<std::string> receive();

    int         listen_ = -1, client_ = -1;
    uint16_t    port_   = 0;
    bool        no_ack_ = false;
    std::string in_; // bytes received and not yet used
};

} // namespace bk
