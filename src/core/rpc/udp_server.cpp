// Copyright 2019 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <array>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <boost/asio.hpp>
#include "common/common_types.h"
#include "common/logging/log.h"
#include "core/arm/cpu_write_trace.h"
#include "core/rpc/packet.h"
#include "core/rpc/udp_server.h"

namespace Core::RPC {

u16 ReadLoopbackPortForTesting() {
    const char* value = std::getenv("LIMOMADA_QA_RPC_PORT");
    if (!value) {
        return 0;
    }
    const std::string_view text{value};
    unsigned port{};
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, port);
    if (parsed.ec != std::errc{} || parsed.ptr != end || port < 1024 || port > 65535) {
        throw std::invalid_argument("Invalid LIMOMADA_QA_RPC_PORT");
    }
    return static_cast<u16>(port);
}

namespace {
boost::asio::ip::udp::endpoint RpcEndpoint() {
    const u16 qa_port = ReadLoopbackPortForTesting();
    if (qa_port != 0) {
        return {boost::asio::ip::address_v4::loopback(), qa_port};
    }
    return {boost::asio::ip::address_v4::any(), 45987};
}
} // namespace

class UDPServer::Impl {
public:
    explicit Impl(std::function<void(std::unique_ptr<Packet>)> new_request_callback)
        : socket(io_context, RpcEndpoint()),
          new_request_callback(std::move(new_request_callback)) {

        StartReceive();
        worker_thread = std::thread([this] { io_context.run(); });
    }

    ~Impl() {
        io_context.stop();
        worker_thread.join();
    }

private:
    static bool ShouldLogError(std::atomic<u64>& counter) {
        const u64 count = counter.fetch_add(1, std::memory_order_relaxed) + 1;
        return (count & (count - 1)) == 0;
    }

    void StartReceive() {
        socket.async_receive_from(boost::asio::buffer(request_buffer), remote_endpoint,
                                  [this](const boost::system::error_code& error, std::size_t size) {
                                      HandleReceive(error, size);
                                  });
    }

    void HandleReceive(const boost::system::error_code& error, std::size_t size) {
        if (error) {
            if (ShouldLogError(receive_error_count)) {
                LOG_WARNING(RPC_Server, "Failed to receive data on UDP socket: {} ({} errors)",
                            error.message(), receive_error_count.load(std::memory_order_relaxed));
            }
        } else if (size >= MIN_PACKET_SIZE && size <= MAX_PACKET_SIZE) {
            PacketHeader header;
            std::memcpy(&header, request_buffer.data(), sizeof(header));
            const bool local_pc_operation = IsSmPcTransfer(header.packet_type) ||
                header.packet_type == PacketType::InsertSmPc ||
                header.packet_type == PacketType::RemoveSmPc ||
                header.packet_type == PacketType::CheckSmPcRemoval ||
                header.packet_type == PacketType::RemoveSmPcPersisted ||
                header.packet_type == PacketType::CheckSmPcPersistedRemoval ||
                header.packet_type == PacketType::InsertSmPcPersisted ||
                header.packet_type == PacketType::CheckSmPcPersistedInsertion;
            const bool automatic_observations = header.packet_type == PacketType::QueryObservations &&
                                               CpuWriteTrace::Instance().ObservationsRequireLoopback();
            const bool local_only = local_pc_operation || automatic_observations ||
                                    header.packet_type == PacketType::QuerySmScene ||
                                    header.packet_type == PacketType::QuerySmLocation ||
                                    header.packet_type == PacketType::ReviveSmPartyPokemon ||
                                    header.packet_type == PacketType::QuerySmCoachTurn;
            if ((size - MIN_PACKET_SIZE) == header.packet_size &&
                (!local_only || remote_endpoint.address().is_loopback())) {
                u8* data = request_buffer.data() + MIN_PACKET_SIZE;
                std::function<void(Packet&)> send_reply_callback =
                    std::bind(&Impl::SendReply, this, remote_endpoint, std::placeholders::_1);
                std::unique_ptr<Packet> new_packet =
                    std::make_unique<Packet>(header, data, send_reply_callback);

                // Send the request to the upper layer for handling
                new_request_callback(std::move(new_packet));
            }
        } else if (ShouldLogError(receive_error_count)) {
            LOG_WARNING(RPC_Server, "Received message with wrong size: {} ({} receive errors)", size,
                        receive_error_count.load(std::memory_order_relaxed));
        }
        StartReceive();
    }

    void SendReply(boost::asio::ip::udp::endpoint endpoint, Packet& reply_packet) {
        const auto data_size = reply_packet.GetPacketDataSize();
        if (data_size > MAX_PACKET_DATA_SIZE) {
            if (ShouldLogError(send_error_count)) {
                LOG_WARNING(RPC_Server, "Refusing oversized RPC reply: {} bytes ({} send errors)",
                            data_size, send_error_count.load(std::memory_order_relaxed));
            }
            return;
        }
        std::array<u8, MAX_PACKET_SIZE> reply_buffer;
        auto reply_header = reply_packet.GetHeader();

        std::memcpy(reply_buffer.data(), &reply_header, sizeof(reply_header));
        std::memcpy(reply_buffer.data() + (4 * sizeof(u32)), reply_packet.GetPacketData().data(),
                    data_size);

        boost::system::error_code error;
        socket.send_to(boost::asio::buffer(reply_buffer.data(), MIN_PACKET_SIZE + data_size),
                       endpoint, 0, error);

        if (error) {
            if (ShouldLogError(send_error_count)) {
                LOG_WARNING(RPC_Server, "Failed to send reply: {} ({} send errors)", error.message(),
                            send_error_count.load(std::memory_order_relaxed));
            }
        } else {
            LOG_DEBUG(RPC_Server, "Sent reply version({}) id=({}) type=({}) size=({})",
                     reply_packet.GetVersion(), reply_packet.GetId(), reply_packet.GetPacketType(),
                     reply_packet.GetPacketDataSize());
        }
    }

    std::thread worker_thread;
    std::atomic<u64> receive_error_count{0};
    std::atomic<u64> send_error_count{0};

    boost::asio::io_context io_context;
    boost::asio::ip::udp::socket socket;
    std::array<u8, MAX_PACKET_SIZE> request_buffer;
    boost::asio::ip::udp::endpoint remote_endpoint;

    std::function<void(std::unique_ptr<Packet>)> new_request_callback;
};

UDPServer::UDPServer(std::function<void(std::unique_ptr<Packet>)> new_request_callback)
    : impl(std::make_unique<Impl>(new_request_callback)) {}

UDPServer::~UDPServer() = default;

} // namespace Core::RPC
