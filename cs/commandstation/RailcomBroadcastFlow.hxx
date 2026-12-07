/** \copyright
 * Copyright (c) 2015, Balazs Racz
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are  permitted provided that the following conditions are met:
 *
 *  - Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 *
 *  - Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 * \file RailcomBroadcastFlow.hxx
 *
 * Listens to messages on the railcom hub, and decodes railcom ID1 and ID2
 * messages coming in channel1 to determine what DCC address decoders are
 * present in the current block. Implemented for multiple channels
 * directly. Exposes the found locomotives using a 16-bit event encoding per
 * channel.
 *
 * @author Balazs Racz
 * @date 13 Dec 2015
 */

#ifndef _BRACZ_CUSTOM_RAILCOMBROADCASTFLOW_HXX_
#define _BRACZ_CUSTOM_RAILCOMBROADCASTFLOW_HXX_

#include <map>

#include "dcc/Address.hxx"
#include "dcc/Defs.hxx"
#include "dcc/RailcomBroadcastDecoder.hxx"
#include "dcc/RailcomHub.hxx"
#include "dcc/packet.h"
#include "freertos_drivers/common/SimpleLog.hxx"
#include "openlcb/ConfigEntry.hxx"
#include "openlcb/EventHandler.hxx"
#include "openlcb/EventHandlerTemplates.hxx"
#include "os/OS.hxx"
#include "utils/ConfigUpdateListener.hxx"

/// Listens to messages on the railcom hub, and decodes railcom ID1 and ID2
/// messages coming in channel1 to determine what DCC address decoders are
/// present in the current block. Implemented for multiple channels
/// directly. Exposes the found locomotives using a 16-bit event encoding per
/// channel.
class RailcomBroadcastFlow : public dcc::RailcomHubPort,
                             openlcb::SimpleEventHandler {
 public:
  static constexpr uint64_t FEEDBACK_EVENTID_BASE = (0x0680ULL << 48);
  using Direction = dcc::RailcomDirection;

 public:
  /// Constructor.
  /// @param parent parent railcom hub flow.
  /// @param node the openlcb node.
  /// @param occupancy_port Optional downstream port (or nullptr). Messages on
  /// channel 0xFD carry track occupancy bitmasks (ch1Data[0]), which this flow
  /// uses to track occupancy and trigger empty-channel events. If non-null, the
  /// occupancy message is forwarded to this port (e.g., an occupancy decoder or
  /// FeedbackBasedOccupancy handler). If nullptr, the message is released.
  /// @param overcurrent_port Optional downstream port (or nullptr). Messages on
  /// channel 0xFE represent overcurrent events. If non-null, they are forwarded
  /// to this port (e.g., an overcurrent handler). If nullptr, the message is
  /// released.
  /// @param debug_port Optional downstream port (or nullptr). Unhandled packets
  /// or packets that fail Channel 1 RailCom decoding are forwarded here for
  /// logging and diagnostics. If nullptr, they are released.
  /// @param channel_count the number of channels.
  /// @param is_command_station true if running on a command station (decays
  /// confidence directly from track feedback packets).
  /// @param register_handlers true to register OpenLCB event handlers.
  RailcomBroadcastFlow(dcc::RailcomHubFlow* parent, openlcb::Node* node,
                       dcc::RailcomHubPortInterface* occupancy_port,
                       dcc::RailcomHubPortInterface* overcurrent_port,
                       dcc::RailcomHubPortInterface* debug_port,
                       unsigned channel_count,
                       bool is_command_station = false,
                       bool register_handlers = true)
      : dcc::RailcomHubPort(parent->service()),
        parent_(parent),
        node_(node),
        occupancyPort_(occupancy_port),
        overcurrentPort_(overcurrent_port),
        debugPort_(debug_port),
        size_(channel_count),
        channels_(new dcc::RailcomBroadcastDecoder[channel_count]),
        isCommandStation_(is_command_station) {
    eventIds_ = new uint64_t[channel_count];
    for (unsigned i = 0; i < size_; ++i) {
      eventIds_[i] = default_event_id(node_->node_id(), i);
    }
    parent_->register_port(this);
    if (register_handlers) {
      register_event_handlers();
    }
  }

  ~RailcomBroadcastFlow() {
    openlcb::EventRegistry::instance()->unregister_handler(this);
    parent_->unregister_port(this);
    delete[] channels_;
    delete[] eventIds_;
  }

  /// Sets the event ID for a given channel. The bottom 16 bits of the event ID
  /// must be clear, representing the start of the 65536-event range for this
  /// channel. Any set bits in the bottom 16 bits of the passed-in event ID will
  /// be cleared. This has to be invoked before the main executor is started
  /// otherwise there is a race condition with the initial p/c reports.
  /// @param channel the channel index (0 to size_ - 1).
  /// @param event_id the new event ID base to use for this channel.
  void set_event_id(unsigned channel, uint64_t event_id) {
    if (channel < size_) {
      eventIds_[channel] = event_id & ~0xFFFFULL;
    }
  }

  /// Gets the event ID base for a given channel.
  /// @param channel the channel index.
  /// @return the event ID base.
  uint64_t event_id_base(unsigned channel) const {
    if (channel < size_) {
      return eventIds_[channel];
    }
    return 0;
  }

  /// Gets the default event ID for a channel based on node ID.
  /// @param node_id the OpenLCB NodeID.
  /// @param channel the channel number.
  /// @return the default event ID base.
  static uint64_t default_event_id(openlcb::NodeID node_id, unsigned channel) {
    extern uint64_t default_railcom_event_id(openlcb::NodeID node_id,
                                             unsigned channel);
    return default_railcom_event_id(node_id, channel);
  }

  /// @return the currently valid DCC address, or zero if no valid address
  /// right now.
  /// @param channel which channel (0 to channel_count)
  uint16_t current_address(unsigned ch) {
    return channels_[ch].current_address();
  }

  /// @return true if the given channel has any railcom report right now.
  bool has_railcom_entry(unsigned ch) {
    return channels_[ch].current_address() != 0 ||
           (channel_is_empty_ & (1u << ch)) == 0;
  }

  /// Decays confidence of locomotive trackers for an addressed DCC packet.
  /// @param address 14-bit DCC address according to 9.2.1.1.
  void decay_loco_addressed(uint16_t address) {
    if (address == 0xFFFF) return;  // Not a valid/supported mobile address

    OSMutexLock l(&lock_);
    // Address-major key: (Address << 16) | Channel
    uint32_t start_key = (uint32_t(address) << 16);

    // Use lower_bound to find the first entry for this address
    auto it = trackers_.lower_bound(start_key);

    // Iterate while the address matches
    while (it != trackers_.end() && ((it->first >> 16) == address)) {
      uint8_t prev_count = it->second.count;
      if (it->second.report_loco_addressed()) {
        pending_deletions_ = true;
      }
      if (prev_count > 0) {
        uint8_t resulting_count = it->second.count;
        logRing_.add((uint16_t(0x10 | resulting_count) << 8) | (address & 0xFF));
      }
      ++it;
    }
  }

  /// Called when a DCC packet is sent to the track.
  /// Ignored in command station mode, where confidence decay is driven directly
  /// by feedback packets from the track.
  /// @param packet The DCC packet that was sent.
  void handle_dcc_packet(const DCCPacket* packet) {
    if (isCommandStation_) return;
    uint16_t address = dcc_to_address(packet->payload[0], packet->payload[1]);
    decay_loco_addressed(address);
  }

  Action entry() override {
    {
      OSMutexLock l(&lock_);
      if (pending_deletions_) {
        // Starts a timeout pass. The flag is cleared at the start of the pass,
        // so a tracker that reaches zero while the pass is running (the DCC
        // packets are processed on a different thread) sets it again and
        // causes another pass. Clearing it at the end would lose such a
        // tracker if the pass has already scanned past it: it would stay at
        // count zero forever, keeping its channel non-empty.
        pending_deletions_ = false;
        current_timeout_key_ = 0;
        new_channel_is_empty_ = (1u << size_) - 1;
        return call_immediately(STATE(check_timeouts));
      }
    }
    auto channel = message()->data()->channel;
    if (channel == 0xff) {
      // occupancy port
      uint32_t new_values = message()->data()->ch1Data[0];
      for (unsigned i = 0; i < size_; ++i) {
        channels_[i].set_occupancy(new_values & (1 << i));
        auto& decoder = channels_[i];
        if (decoder.current_address() != decoder.lastAddress_) {
          // We need to send a fake railcom packet to ourselves to allow the
          // channel empty events to be generated.
          auto* b = alloc();
          b->data()->reset(0, 0xFF00);
          b->data()->channel = i;
          send(b);
        }
      }
      if (occupancyPort_) {
        occupancyPort_->send(transfer_message());
      } else {
        release();
      }
      return exit();
    }
    if (channel == 0xfe) {
      if (overcurrentPort_) {
        overcurrentPort_->send(transfer_message());
      } else {
        release();
      }
      return exit();
    }

    // Start processing ch2
    return call_immediately(STATE(process_ch2));
  }

  /// One step of a timeout pass (started by entry()). Deletes the trackers
  /// with zero count, sending their exit events, and recomputes
  /// channel_is_empty_.
  Action check_timeouts() {
    OSMutexLock l(&lock_);
    // See if we need to report a channel empty.
    unsigned last_channel = current_timeout_key_ & 0xffff;
    if (current_timeout_key_ &&
        (channel_pending_empty_ & (1u << last_channel)) &&
        (num_loco_in_channel_locked(last_channel) == 0)) {
      return allocate_and_call(node_->iface()->global_message_write_flow(),
                               STATE(send_channel_empty));
    }

    // Find tracker with count 0
    auto it =
        trackers_.lower_bound(current_timeout_key_);  // Start from saved key
    while (it != trackers_.end()) {
      if (it->second.count == 0) {
        current_timeout_key_ = it->first;
        trackers_.erase(it);  // Remove from map
        return allocate_and_call(node_->iface()->global_message_write_flow(),
                                 STATE(send_timeout_event));
      } else {
        // This channel is nonempty.
        new_channel_is_empty_ &= ~(1u << (it->first & 0xffff));
      }
      ++it;
    }
    // Reached end, reset key. pending_deletions_ is not cleared here, see
    // entry().
    current_timeout_key_ = 0;
    channel_is_empty_ = new_channel_is_empty_;
    return call_immediately(STATE(entry));
  }

  Action send_timeout_event() {
    auto* b =
        get_allocation_result(node_->iface()->global_message_write_flow());
    uint16_t addr = current_timeout_key_ >> 16;
    unsigned ch = current_timeout_key_ & 0xFFFF;

    b->data()->reset(openlcb::Defs::MTI_EVENT_REPORT, node_->node_id(),
                     openlcb::eventid_to_buffer(
                         address_to_eventid(ch, addr, Direction::EXIT)));
    b->set_done(n_.reset(this));
    node_->iface()->global_message_write_flow()->send(b);
    // Loop back to check for more timeouts
    return wait_and_call(STATE(check_timeouts));
  }

  Action process_ch2() {
    auto& msg = *message()->data();
    if (msg.channel >= size_) {
      return call_immediately(STATE(process_ch1));
    }

    // Extract address from dccAddress
    uint16_t addr = dcc_to_address(msg.dccAddress >> 8, msg.dccAddress & 0xFF);

    if (isCommandStation_ && addr != 0xFFFF) {
      if (size_ == 1 || msg.channel <= lastDecayedChannel_ ||
          msg.feedbackKey != lastDecayedFeedbackKey_) {
        lastDecayedFeedbackKey_ = msg.feedbackKey;
        lastDecayedChannel_ = msg.channel;
        decay_loco_addressed(addr);
      }
    }

    if (msg.ch2Size == 0) {
      return call_immediately(STATE(process_ch1));
    }

    // Check Ch2 validity
    for (unsigned i = 0; i < msg.ch2Size; ++i) {
      if (dcc::railcom_decode[msg.ch2Data[i]] == dcc::RailcomDefs::INV) {
        return call_immediately(STATE(process_ch1));  // Garbage
      }
    }

    if (addr == 0xFFFF) {
      return call_immediately(STATE(process_ch1));  // Invalid address
    }

    {
      OSMutexLock l(&lock_);
      // Address-Major Key: (Address << 16) | Channel
      uint32_t key = (uint32_t(addr) << 16) | msg.channel;
      bool is_new = false;
      bool dir_changed = false;
      uint8_t resulting_count = 0;
      auto it = trackers_.find(key);
      if (it == trackers_.end()) {
        is_new = true;
        // The channel is not empty any more. (channel_is_empty_ is otherwise
        // only recomputed by the timeout passes.)
        channel_is_empty_ &= ~(1u << msg.channel);
        auto& tracker = trackers_[key];
        tracker.report_loco_seen();
        // Double count for new entries
        tracker.report_loco_seen();
        resulting_count = tracker.count;
        if (msg.haveCh2Dir) {
          tracker.direction = msg.ch2Dir ? Direction::WEST : Direction::EAST;
        }
      } else {
        it->second.report_loco_seen();
        resulting_count = it->second.count;
        if (msg.haveCh2Dir) {
          Direction new_dir = msg.ch2Dir ? Direction::WEST : Direction::EAST;
          if (it->second.direction != new_dir) {
            it->second.direction = new_dir;
            dir_changed = true;
          }
        }
      }
      logRing_.add((uint16_t(0x20 | resulting_count) << 8) | (addr & 0xFF));

      if (is_new || dir_changed) {
        current_timeout_key_ = key;  // Reuse this member for new loco key
        return allocate_and_call(node_->iface()->global_message_write_flow(),
                                 STATE(send_ch2_event));
      }
    }

    return call_immediately(STATE(process_ch1));
  }

  Action send_ch2_event() {
    auto* b =
        get_allocation_result(node_->iface()->global_message_write_flow());
    unsigned ch = current_timeout_key_ & 0xffff;
    uint16_t addr = current_timeout_key_ >> 16;
    Direction dir = Direction::UNKNOWN;
    {
      OSMutexLock l(&lock_);
      auto it = trackers_.find(current_timeout_key_);
      if (it != trackers_.end()) {
        dir = it->second.direction;
      }
    }

    b->data()->reset(openlcb::Defs::MTI_EVENT_REPORT, node_->node_id(),
                     openlcb::eventid_to_buffer(
                         address_to_eventid(ch, addr, dir)));
    b->set_done(n_.reset(this));
    node_->iface()->global_message_write_flow()->send(b);

    return wait_and_call(STATE(process_ch1));
  }

  Action process_ch1() {
    auto channel = message()->data()->channel;
    if (channel >= size_ ||
        !channels_[channel].process_packet(*message()->data())) {
      if (debugPort_) {
        debugPort_->send(transfer_message());
      } else {
        release();
      }
      return exit();
    }
    auto& decoder = channels_[channel];
    if (decoder.current_address() == decoder.lastAddress_) {
      if (decoder.current_address() != 0 &&
          decoder.current_direction() != decoder.last_direction()) {
        // Address is unchanged, but direction became known or changed.
        return allocate_and_call(node_->iface()->global_message_write_flow(),
                                 STATE(send_event));
      }
      return release_and_exit();
    }
    // Checks if last address has channel2 reports.
    uint16_t addr = railcom_id12_to_address(decoder.lastAddress_);
    uint32_t key = (uint32_t(addr) << 16) | channel;
    auto it = trackers_.find(key);
    if (it != trackers_.end() && it->second.count > 0) {
      // There are still channel2 reports about this locomotive. We don't send
      // an exit event now. We will send it when the channel2 count reaches 0.
      return call_immediately(STATE(prepare_ch1_on));
    }
    if (decoder.lastAddress_ == 0 &&
        (channel_pending_empty_ & (1u << channel))) {
      // We suppressed the zero event, so we'll suppress the zero exit too.
      channel_pending_empty_ &= ~(1u << channel);
      return call_immediately(STATE(prepare_ch1_on));
    }
    // Now: Sends invalid event report.
    return allocate_and_call(node_->iface()->global_message_write_flow(),
                             STATE(send_invalid));
  }

  Action send_invalid() {
    auto channel = message()->data()->channel;
    auto& decoder = channels_[channel];
    auto* b =
        get_allocation_result(node_->iface()->global_message_write_flow());
    uint16_t addr = railcom_id12_to_address(decoder.lastAddress_);

    b->data()->reset(
        openlcb::Defs::MTI_EVENT_REPORT, node_->node_id(),
        openlcb::eventid_to_buffer(address_to_eventid(channel, addr, Direction::EXIT)));
    b->set_done(n_.reset(this));
    node_->iface()->global_message_write_flow()->send(b);
    return wait_and_call(STATE(prepare_ch1_on));
  }

  Action prepare_ch1_on() {
    auto channel = message()->data()->channel;
    auto& decoder = channels_[channel];
    if (decoder.current_address() == 0) {
      // Seems like we're empty. Let's check if there are any other locomotives
      // in this channel.
      OSMutexLock l(&lock_);
      if (num_loco_in_channel_locked(channel) > 0) {
        // skips sending empty event.
        channel_pending_empty_ |= (1u << channel);
        decoder.lastAddress_ = decoder.current_address();
        decoder.set_last_direction(Direction::UNKNOWN);
        return release_and_exit();
      }
    }
    return allocate_and_call(node_->iface()->global_message_write_flow(),
                             STATE(send_event));
  }

  /// Counts the number of locomotives in a given channel in tracker_.
  unsigned num_loco_in_channel_locked(unsigned channel) {
    unsigned count = 0;
    for (const auto& kv : trackers_) {
      if ((kv.first & 0xffff) == channel) {
        ++count;
      }
    }
    return count;
  }

  /// Sends a pending "empty" event for a broadcast channel, then returns to
  /// delayed timeouts processing.
  Action send_channel_empty() {
    unsigned channel = current_timeout_key_ & 0xffff;
    auto* b =
        get_allocation_result(node_->iface()->global_message_write_flow());
    // Empty (short address 0).
    uint16_t addr = (dcc::Defs::ADR_MOBILE_SHORT << 8) | 0;

    b->data()->reset(
        openlcb::Defs::MTI_EVENT_REPORT, node_->node_id(),
        openlcb::eventid_to_buffer(address_to_eventid(channel, addr, Direction::UNKNOWN)));
    b->set_done(n_.reset(this));
    node_->iface()->global_message_write_flow()->send(b);
    channel_pending_empty_ &= ~(1u << channel);
    return wait_and_call(STATE(check_timeouts));
  }

  /// Sends the ON event from a broadcast message processing.
  Action send_event() {
    auto channel = message()->data()->channel;
    auto& decoder = channels_[channel];
    auto* b =
        get_allocation_result(node_->iface()->global_message_write_flow());
    uint16_t addr = railcom_id12_to_address(decoder.current_address());
    Direction dir = decoder.current_direction();
    b->data()->reset(
        openlcb::Defs::MTI_EVENT_REPORT, node_->node_id(),
        openlcb::eventid_to_buffer(address_to_eventid(channel, addr, dir)));
    b->set_done(n_.reset(this));
    node_->iface()->global_message_write_flow()->send(b);
    decoder.lastAddress_ = decoder.current_address();
    decoder.set_last_direction(dir);
    release();
    return wait_and_call(STATE(finish));
  }

  Action finish() { return release_and_exit(); }

 private:
  /// Converts a DCC address and track direction to an Event ID for RailCom reporting.
  ///
  /// @param channel 0-15, the channel ID for a multichannel detector to use.
  /// @param address 14-bit DCC address in 9.2.1.1 format.
  /// @param dir Direction to encode (EXIT=0x0000, WEST=0x4000, EAST=0x8000, UNKNOWN=0xC000).
  ///
  /// @return event ID to send as event report.
  uint64_t address_to_eventid(unsigned channel, uint16_t address, Direction dir) {
    uint64_t ret = eventIds_[channel];
    uint16_t val = (static_cast<uint16_t>(dir) << 14) | (address & 0x3FFF);
    ret |= val;
    return ret;
  }

  /// Backwards-compatible helper to encode DCC address and entry/exit status into an event ID.
  ///
  /// @param channel 0-15, the channel ID for a multichannel detector to use.
  /// @param address 14-bit DCC address in 9.2.1.1 format.
  /// @param entry true for entry (UNKNOWN direction), false for exit.
  ///
  /// @return event ID to send as event report.
  uint64_t address_to_eventid(unsigned channel, uint16_t address, bool entry) {
    return address_to_eventid(channel, address, entry ? Direction::UNKNOWN : Direction::EXIT);
  }

  /// Helper to decode a DCC address from the first two bytes of a
  /// packet/feedback.
  /// @param b0 First byte (address byte or command byte for
  /// extended/accessory).
  /// @param b1 Second byte.
  /// @return 14-bit DCC address according to 9.2.1.1 or 0xFFFF if
  /// invalid/unsupported.
  static uint16_t dcc_to_address(uint8_t b0, uint8_t b1) {
    if (b0 == 0 || b0 == 0xFF) return 0xFFFF;  // Broadcast or Idle

    if ((b0 >= 0xC0) && (b0 <= (0xC0 | dcc::Defs::MAX_MOBILE_LONG))) {
      // Long address: 11AAAAAA AAAAAAAA
      return ((b0 & 0x3F) << 8) | b1;
    } else if ((b0 & 0x80) == 0) {
      // Short address: 0AAAAAAA
      if (b0 == 0) return 0xFFFF;  // Broadcast again
      return b0 | (dcc::Defs::ADR_MOBILE_SHORT << 8);
    }
    // Accessory/Extended Accessory/Consist logic could be added here if needed
    return 0xFFFF;
  }

  /// Decoders a railcom id1/id2 bytes into a 14-bit 9.2.1.1 address.
  ///
  /// @param address Railcom report, id1 is in MSB, id2 in LSB.
  ///
  /// @return 14-bit 9.2.1.1 address.
  ///
  static uint16_t railcom_id12_to_address(uint16_t address) {
    // These are from the DCC standard for railcom.
    static constexpr uint16_t LONG_ADDRESS_BIT = 0x8000;
    static constexpr uint16_t CONSIST_ADDRESS_BIT = (0b01100000) << 8;
    static constexpr uint16_t LONG_ADDRESS_MASK = (1u << 14) - 1;

    if ((address & CONSIST_ADDRESS_BIT) == CONSIST_ADDRESS_BIT) {
      return (address & 0x7F) | (dcc::Defs::ADR_CONSIST_SHORT << 8);
    } else if ((address & ~0xC000) > 127 ||
               ((address & ~LONG_ADDRESS_MASK) == LONG_ADDRESS_BIT) ||
               ((address & ~LONG_ADDRESS_MASK) == 0xC000)) {
      // Long address
      return std::min((unsigned)address & LONG_ADDRESS_MASK,
                      (unsigned)dcc::DccLongAddress::ADDRESS_MAX);
    } else {
      // Short address
      return (address & 0x7F) | (dcc::Defs::ADR_MOBILE_SHORT << 8);
    }
  }

  void handle_identify_producer(const EventRegistryEntry& registry_entry,
                                EventReport* event,
                                BarrierNotifiable* done) override {
    AutoNotify an(done);
    unsigned ch = registry_entry.user_arg;
    if (ch >= size_) return;
    uint16_t query = event->event & 0xFFFF;

    OSMutexLock l(&lock_);

    auto send_msg = [&](openlcb::Defs::MTI mti, uint64_t ev) {
      Buffer<openlcb::GenMessage> *b;
      node_->iface()->global_message_write_flow()->pool()->alloc(&b, nullptr);
      b->data()->reset(mti, node_->node_id(), openlcb::eventid_to_buffer(ev));
      b->set_done(done->new_child());
      node_->iface()->global_message_write_flow()->send(b);
    };

    if (query == 0) {
      // Query for the base: report all currently present locomotives in this channel.

      // True if locomotive address 0 (long address 0) is observed among active locomotives.
      bool loco_zero_seen = false;
      // Direction of locomotive 0 if seen (defaults to EXIT when not present).
      Direction loco_zero_state = Direction::EXIT;

      // 1. Iterate and respond with all currently active locomotives.

      // True if Channel 1 (broadcast) currently has a valid decoded locomotive.
      bool have_ch1 = false;
      // 14-bit DCC address in 9.2.1.1 format decoded from Channel 1 RailCom ID1/ID2 bytes.
      uint16_t ch1_loco_addr_dcc9211 = 0xFFFF;
      if (channels_[ch].lastAddress_ != 0) {
        ch1_loco_addr_dcc9211 = railcom_id12_to_address(channels_[ch].lastAddress_);
        if (ch1_loco_addr_dcc9211 != 0xFFFF) {
          have_ch1 = true;
          Direction dir = channels_[ch].last_direction();
          uint64_t actual_event = address_to_eventid(ch, ch1_loco_addr_dcc9211, dir);
          send_msg(openlcb::Defs::MTI_PRODUCER_IDENTIFIED_VALID, actual_event);
          if ((ch1_loco_addr_dcc9211 & 0x3FFF) == 0) {
            loco_zero_seen = true;
            loco_zero_state = dir;
          }
        }
      }

      // Report all active Channel 2 trackers
      bool have_trackers = false;
      for (const auto& pair : trackers_) {
        unsigned tracker_ch = pair.first & 0xFFFF;
        if (tracker_ch == ch && pair.second.count > 0) {
          have_trackers = true;
          // 14-bit DCC address in 9.2.1.1 format stored in tracker key.
          uint16_t tracker_loco_addr_dcc9211 = pair.first >> 16;
          if (have_ch1 && ch1_loco_addr_dcc9211 == tracker_loco_addr_dcc9211) continue;
          Direction dir = pair.second.direction;
          uint64_t actual_event = address_to_eventid(ch, tracker_loco_addr_dcc9211, dir);
          send_msg(openlcb::Defs::MTI_PRODUCER_IDENTIFIED_VALID, actual_event);
          if ((tracker_loco_addr_dcc9211 & 0x3FFF) == 0) {
            loco_zero_seen = true;
            loco_zero_state = dir;
          }
        }
      }

      // 2. Respond with producer identified 0 (valid if long address 0 is not present in the block, invalid if present)
      bool is_valid = !loco_zero_seen || (loco_zero_state == Direction::EXIT);
      send_msg(is_valid ? openlcb::Defs::MTI_PRODUCER_IDENTIFIED_VALID
                        : openlcb::Defs::MTI_PRODUCER_IDENTIFIED_INVALID,
               event->event);

      // 3. In case there are no locomotives, emit producer identified valid for the F800 event
      // to notify consumers that they should clear the state.
      if (!have_ch1 && !have_trackers) {
        send_msg(openlcb::Defs::MTI_PRODUCER_IDENTIFIED_VALID,
                 eventIds_[ch] | 0xF800);
      }

      // 4. Respond with producer range identified for the entire 64k range
      uint64_t range = openlcb::EncodeRange(eventIds_[ch], 65536);
      send_msg(openlcb::Defs::MTI_PRODUCER_IDENTIFIED_RANGE, range);
    } else {
      // Query for a specific address
      bool found = false;
      Direction actual_dir = Direction::UNKNOWN;
      uint16_t query_addr = query & 0x3FFF;
      uint16_t query_state = query & 0xC000;
      if (query_addr == 0x3800) {
        // Special case: 0x3800 is the "track is empty" address.
        // It is considered present (found) if and only if there are NO locomotives in the block.
        bool have_locos = false;
        if (channels_[ch].lastAddress_ != 0) {
          uint16_t addr = railcom_id12_to_address(channels_[ch].lastAddress_);
          if (addr != 0xFFFF) {
            have_locos = true;
          }
        }
        if (!have_locos) {
          for (const auto& pair : trackers_) {
            if ((pair.first & 0xFFFF) == ch && pair.second.count > 0) {
              have_locos = true;
              break;
            }
          }
        }
        found = !have_locos;
        actual_dir = Direction::UNKNOWN;
      } else {
        if (channels_[ch].lastAddress_ != 0) {
          // 14-bit DCC address in 9.2.1.1 format decoded from Channel 1 RailCom ID1/ID2 bytes.
          uint16_t ch1_loco_addr_dcc9211 =
              railcom_id12_to_address(channels_[ch].lastAddress_);
          if (ch1_loco_addr_dcc9211 == query_addr) {
            found = true;
            actual_dir = channels_[ch].last_direction();
          }
        }
        uint32_t key = (uint32_t(query_addr) << 16) | ch;
        auto it = trackers_.find(key);
        if (it != trackers_.end() && it->second.count > 0) {
          found = true;
          if (actual_dir == Direction::UNKNOWN) {
            actual_dir = it->second.direction;
          }
        }
      }

      bool is_valid = false;
      bool emit_second_valid = false;

      if (!found) {
        // Not present: valid for exit query (0x0000), invalid for presence queries
        is_valid = (query_state == 0);
      } else {
        // Present: invalid for exit query (0x0000)
        if (query_state == 0) {
          is_valid = false;
        } else if (query_state == 0xC000) {
          // Query with direction unknown
          is_valid = true;
          if (actual_dir != Direction::UNKNOWN) {
            emit_second_valid = true;
          }
        } else if (query_state == 0x4000) {
          // Query for West
          is_valid = (actual_dir == Direction::WEST);
        } else if (query_state == 0x8000) {
          // Query for East
          is_valid = (actual_dir == Direction::EAST);
        }
      }

      send_msg(is_valid ? openlcb::Defs::MTI_PRODUCER_IDENTIFIED_VALID
                        : openlcb::Defs::MTI_PRODUCER_IDENTIFIED_INVALID,
               event->event);

      if (emit_second_valid) {
        uint64_t actual_event = address_to_eventid(ch, query_addr, actual_dir);
        send_msg(openlcb::Defs::MTI_PRODUCER_IDENTIFIED_VALID, actual_event);
      }
    }
  }

  void handle_identify_global(const EventRegistryEntry& registry_entry,
                              EventReport* event,
                              BarrierNotifiable* done) override {
    if (event->dst_node && event->dst_node != node_) {
      return done->notify();
    }
    unsigned ch = registry_entry.user_arg;
    // We are a producer of these events.
    uint64_t range = openlcb::EncodeRange(registry_entry.event, 65536);
    event->event_write_helper<1>()->WriteAsync(
        node_, openlcb::Defs::MTI_PRODUCER_IDENTIFIED_RANGE,
        openlcb::WriteHelper::global(), openlcb::eventid_to_buffer(range),
        done->new_child());

    bool have_locos = false;
    if (ch < size_) {
      OSMutexLock l(&lock_);
      if (channels_[ch].lastAddress_ != 0) {
        uint16_t addr = railcom_id12_to_address(channels_[ch].lastAddress_);
        if (addr != 0xFFFF) {
          have_locos = true;
        }
      }
      if (!have_locos) {
        for (const auto& pair : trackers_) {
          if ((pair.first & 0xFFFF) == ch && pair.second.count > 0) {
            have_locos = true;
            break;
          }
        }
      }
    }
    if (!have_locos) {
      event->event_write_helper<2>()->WriteAsync(
          node_, openlcb::Defs::MTI_PRODUCER_IDENTIFIED_VALID,
          openlcb::WriteHelper::global(),
          openlcb::eventid_to_buffer(registry_entry.event | 0xF800),
          done->new_child());
    }
    done->maybe_done();
  }

 protected:
  void register_event_handlers() {
    for (unsigned i = 0; i < size_; ++i) {
      uint64_t ch_event = eventIds_[i];
      unsigned mask = openlcb::EventRegistry::align_mask(&ch_event, 65536);
      openlcb::EventRegistry::instance()->register_handler(
          EventRegistryEntry(this, ch_event, i), mask);
    }
  }

  dcc::RailcomHubFlow* parent_;
  openlcb::Node* node_;
  dcc::RailcomHubPortInterface* occupancyPort_;
  dcc::RailcomHubPortInterface* overcurrentPort_;
  dcc::RailcomHubPortInterface* debugPort_;
  unsigned size_;
  dcc::RailcomBroadcastDecoder* channels_;
  /// Event ID bases for each channel. The bottom 16 bits of each event ID
  /// are assumed to be clear (0), as they are used to encode the DCC address
  /// and entry/exit flags for the channel's reports.
  uint64_t* eventIds_;
  BarrierNotifiable n_;

  /// Tracks the presence confidence of a single locomotive on a specific
  /// channel.
  struct LocoTracker {
    /// Confidence count. Incremented when replies are received, decremented
    /// when the locomotive is addressed without receiving a reply.
    uint8_t count = 0;
    /// Maximum confidence count.
    static constexpr uint8_t MAX_COUNT = 10;
    /// Last detected track orientation for this locomotive.
    Direction direction = Direction::UNKNOWN;

    /// Called when a RailCom reply is received.
    void report_loco_seen() {
      if (count <= MAX_COUNT - 2)
        count += 2;
      else
        count = MAX_COUNT;
    }

    /// Called when a DCC packet is sent.
    /// @return true if the confidence reached zero (loco missing).
    bool report_loco_addressed() {
      if (count > 0) {
        count--;
        if (count == 0) return true;
      }
      return false;
    }
  };

  /// Map of active locomotive trackers.
  /// Key: (Address << 16) | Channel.
  std::map<uint32_t, LocoTracker> trackers_;

  /// Key of the next tracker to check for timeout during iteration.
  uint32_t current_timeout_key_ = 0;

  /// Flag indicating if there are pending deletions to process.
  bool pending_deletions_ = false;

  /// Bitmask of which channels seem to be empty, but have not yet sent an
  /// "empty" state to the bus.
  uint16_t channel_pending_empty_ = 0;

  /// 1 for each bit where the channel there does not have any ch2 entries.
  uint16_t channel_is_empty_ = 0xffff;
  /// Channel is empty that is being computed.
  uint16_t new_channel_is_empty_ = 0;

  /// Mutex protecting the trackers map and associated state.
  OSMutex lock_;

  /// Ring buffer logging recent tracker confidence and address updates for debugging.
  LogRing<uint16_t, 256> logRing_;

  /// True if this flow runs on a command station (decays confidence directly from
  /// track feedback packets rather than DCC receiver handle_dcc_packet).
  bool isCommandStation_{false};
  /// Feedback channel of the last feedback packet that triggered a decay.
  uint8_t lastDecayedChannel_{0xFF};
  /// Feedback key of the last feedback packet that triggered a decay.
  uintptr_t lastDecayedFeedbackKey_{0};
};

class ConfiguredRailcomBroadcastFlow : public RailcomBroadcastFlow,
                                       public DefaultConfigUpdateListener {
 public:
  /// Constructor.
  /// @param parent parent railcom hub flow.
  /// @param node the openlcb node.
  /// @param occupancy_port Optional downstream port (or nullptr). Messages on
  /// channel 0xFD carry track occupancy bitmasks (ch1Data[0]), which this flow
  /// uses to track occupancy and trigger empty-channel events. If non-null, the
  /// occupancy message is forwarded to this port (e.g., an occupancy decoder or
  /// FeedbackBasedOccupancy handler). If nullptr, the message is released.
  /// @param overcurrent_port Optional downstream port (or nullptr). Messages on
  /// channel 0xFE represent overcurrent events. If non-null, they are forwarded
  /// to this port (e.g., an overcurrent handler). If nullptr, the message is
  /// released.
  /// @param debug_port Optional downstream port (or nullptr). Unhandled packets
  /// or packets that fail Channel 1 RailCom decoding are forwarded here for
  /// logging and diagnostics. If nullptr, they are released.
  /// @param channel_count the number of channels.
  /// @param event_ch0 configuration entry representing the event ID for the
  /// first channel (channel 0).
  /// @param event_ch1 configuration entry representing the event ID for the
  /// second channel (channel 1). These are the eventids for the first TWO
  /// channels. The rest are deduced by the stride between these two. If there
  /// is only one channel, give that entry twice.
  /// @param is_command_station true if running on a command station (decays
  /// confidence directly from track feedback packets).
  ConfiguredRailcomBroadcastFlow(dcc::RailcomHubFlow* parent,
                                 openlcb::Node* node,
                                 dcc::RailcomHubPortInterface* occupancy_port,
                                 dcc::RailcomHubPortInterface* overcurrent_port,
                                 dcc::RailcomHubPortInterface* debug_port,
                                 unsigned channel_count,
                                 const openlcb::EventConfigEntry& event_ch0,
                                 const openlcb::EventConfigEntry& event_ch1,
                                 bool is_command_station = false)
      : RailcomBroadcastFlow(parent, node, occupancy_port, overcurrent_port,
                             debug_port, channel_count, is_command_station,
                             false),
        eventCh0_(event_ch0),
        eventCh1_(event_ch1) {}

  ~ConfiguredRailcomBroadcastFlow() {}

  void factory_reset(int fd) override {
    uint32_t stride = eventCh1_.offset() - eventCh0_.offset();
    for (unsigned i = 0; i < size_; ++i) {
      uint32_t offset_i = eventCh0_.offset() + i * stride;
      openlcb::EventConfigEntry entry(offset_i);
      uint64_t default_val = default_event_id(node_->node_id(), i);
      entry.write(fd, default_val);
    }
  }

  UpdateAction apply_configuration(int fd, bool initial_load,
                                   BarrierNotifiable* done) override {
    AutoNotify n(done);

    uint32_t stride = eventCh1_.offset() - eventCh0_.offset();

    if (initial_load) {
      // Load event IDs for each channel from the configuration space.
      for (unsigned i = 0; i < size_; ++i) {
        uint32_t offset_i = eventCh0_.offset() + i * stride;
        openlcb::EventConfigEntry entry(offset_i);
        uint64_t event_id = entry.read(fd);
        uint8_t first_byte = event_id >> 56;
        if (first_byte == 0 || first_byte == 0xff) {
          // Invalid value, need to factory reset it.
          event_id = default_event_id(node_->node_id(), i);
          entry.write(fd, event_id);
        }
        set_event_id(i, event_id);
      }

      // Register the configured event handlers.
      register_event_handlers();
      return ConfigUpdateListener::UPDATED;
    } else {
      // Check if any configured event ID has changed.
      bool changed = false;
      for (unsigned i = 0; i < size_; ++i) {
        uint32_t offset_i = eventCh0_.offset() + i * stride;
        openlcb::EventConfigEntry entry(offset_i);
        uint64_t event_id = entry.read(fd);
        if (event_id != event_id_base(i)) {
          changed = true;
          break;
        }
      }

      if (changed) {
        return ConfigUpdateListener::REBOOT_NEEDED;
      }
      return ConfigUpdateListener::UPDATED;
    }
  }

 private:
  const openlcb::EventConfigEntry eventCh0_;
  const openlcb::EventConfigEntry eventCh1_;
};

#endif  // _BRACZ_CUSTOM_RAILCOMBROADCASTFLOW_HXX_
