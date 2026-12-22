/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef COMMUNICATION_ELEMENTS_H
#define COMMUNICATION_ELEMENTS_H

#include "BackupPath.h"
#include "CorruptionFunctions.h"
#include "DelayFunctions.h"
#include "DropFunctions.h"
#include "Information.h"
#include "MessageInjection.h"
#include "MessageMark.h"
#include "Seeding.h"

#include "SerialisationHelper.h"
#include "graaflib/types.h"
#include "../utils/Mode.h"
#include <ser20/types/polymorphic.hpp>

#include <cassert>
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <vector>
#include <nlohmann/json.hpp>

class MonitoredPath;
class NetworkGraph;

/**
 * Copy of a message that an element holds (DelayFunction::setHolding): what it needs to go on along its path when the
 * element lets it go. 'time_received' is set then.
 */
struct HeldMessage {
    HeldMessage() = default;  // For deserialization
    HeldMessage(const InformationReceived& info, bool control_, uint8_t mark_ = 0) :
        control(control_), id(info.id), value(info.value), time_sent(info.time_sent), destination(info.destination), path(info.path),
        topic(info.topic), tase2_data(info.tase2_data), time_received(info.time_received), mark(mark_) {}

    bool control = false;  // a ControlReceived, else a MeasurementReceived
    std::string id;
    Value value;
    double time_sent = 0.0;
    std::string destination;
    std::vector<graaf::vertex_id_t> path;
    std::string topic;
    std::optional<tase2::Tase2Extension> tase2_data;
    double time_received = 0.0;  // when it reached the element while held; when it leaves once its time is given
    uint32_t hop = 0;            // where the element is on its path (NetworkGraph::carryOn)
    uint8_t mark = 0;            // its mark (MessageMark.h), the mark of the message in progress when it was held
    uint64_t injection = 0;      // a message injected at a node (mark with message_mark::kForged): the identity of its
                                 // contingency (MessageInjection::identity)

    // The mark is written in the highest byte of the hop (a place on a path, below 2^24): a dump of messages without
    // a mark is the one written before the mark existed, and such a dump is read with the mark at 0. The identity of
    // the contingency follows, for an injected message only: a dump without one is the one written before
    static constexpr uint32_t kHopBits = 24;

    template<class Archive>
    void save(Archive& ar) const {
        const uint32_t hop_and_mark = (hop & ((uint32_t{1} << kHopBits) - 1)) | (static_cast<uint32_t>(mark) << kHopBits);
        ar(control, id, value, time_sent, destination, path, topic, tase2_data, time_received, hop_and_mark);
        if (mark & message_mark::kForged) ar(injection);
    }

    template<class Archive>
    void load(Archive& ar) {
        uint32_t hop_and_mark = 0;
        ar(control, id, value, time_sent, destination, path, topic, tase2_data, time_received, hop_and_mark);
        hop = hop_and_mark & ((uint32_t{1} << kHopBits) - 1);
        mark = static_cast<uint8_t>(hop_and_mark >> kHopBits);
        if (mark & message_mark::kForged) ar(injection);
    }
};

/**
 * Abstract class for CommunicationLinks and CommunicationNodes
 */
class CommunicationElement {
    public:
        CommunicationElement() = default;
        virtual ~CommunicationElement() = default;  // Abstract class
        CommunicationElement(const CommunicationElement&) = delete;  // Avoid accidental slicing
        CommunicationElement& operator=(const CommunicationElement&) = delete;

        /**
         * Apply the delay, drop, and corruption functions of this element to info.
         * Returns 1 if the info is dropped, else 0.
         * The information (value, and time_received) is modified in place.
         */
        virtual bool apply(MeasurementReceived& info);

        /**
         * Apply the delay, drop, and corruption functions of this element to info.
         * Returns 1 if the info is dropped, else 0.
         * The information (value, and time_received) is modified in place.
         */
        virtual bool apply(ControlReceived& info);

        /**
         * Set the delay function of the element, based on the function_config json
         * If mode is set to Validate, the function_config is parsed (checking for errors), but not actually implemented
         * If mode is set to Execute, it is parsed and actually implemented
         */
        void setDelayFunction(const nlohmann::json::basic_json::value_type& function_config, Mode mode=Mode::Execute);

        /**
         * Set the drop function of the element, based on the function_config json
         * If mode is set to Validate, the function_config is parsed (checking for errors), but not actually implemented
         * If mode is set to Execute, it is parsed and actually implemented
         */
        void setDropFunction(const nlohmann::json::basic_json::value_type& function_config, Mode mode=Mode::Execute);

        /**
         * Give the element a list of corruption functions, based on the json array of their descriptions: the registry
         * of corruption functions (FunctionRegistry.h) builds each one from its "type".
         * An entry of type "pattern" is a contingency: it is laid over the functions the element is configured with,
         * after them and after the contingencies already in force, and the element removes it when it is over
         * (CorruptionFunction::endsAt()); the pattern "clear" ends instead the contingencies in force before it.
         * The other entries are the functions the element is configured with from now on, in their order: a list
         * with at least one of them, or without any entry, replaces the configured functions, and a list of
         * contingencies only leaves them as they are, with their state. No list but one with "clear" ends a contingency.
         * If mode is set to Validate, every entry is parsed (checking for errors), but nothing is implemented
         * If mode is set to Execute, the list is implemented, unless one of its entries is refused
         */
        void setCorruptionFunctions(const nlohmann::json& list, Mode mode=Mode::Validate);

        /**
         * End the contingency patterns that act on the element (the contingencies laid over its corruption functions,
         * then the "clear" pattern on its delay and drop functions).
         * An element without a pattern is left as it is. Returns whether the element changed.
         */
        bool clearContingencies();

        /**
         * Remove the contingencies laid over the corruption functions, and nothing else. Returns whether there was one.
         * A clear of several elements calls it on each of them before clearContingencies() on any: the end of a failure
         * makes states cross other elements at once.
         */
        bool endCorruptionContingencies();

        nlohmann::json getDelayFunctionConfig() const { return delay_function_config_; }

        nlohmann::json getDropFunctionConfig() const { return drop_function_config_; }

        /** The corruption functions the element is configured with: the contingencies laid over them are in its state. */
        nlohmann::json getCorruptionFunctionConfigs() const {
            return std::vector<nlohmann::json>(corruption_function_configs_.begin(), corruption_function_configs_.begin() + configured_corruption_functions_);
        }

        /** Number of corruption functions a message goes through on this element: the configured ones and the contingencies. */
        size_t corruptionFunctionsApplied() const { return corruption_functions_.size(); }

        nlohmann::json getElementConfig() const {
            nlohmann::json config = {
                {"delay_function", delay_function_config_},
                {"drop_function", drop_function_config_},
                {"corruption_functions", getCorruptionFunctionConfigs()},
            };
            if (backup_) config["backup"] = backup_->config();
            return config;
        }

        /**
         * Give the element a backup path, change it, or remove it (null), from the block "backup" of a configuration or
         * a command (BackupPath.h): {"switchover": <s>, "delay_function": {...}, "drop_function": {...}}. On an element
         * without a backup the block must give the switchover; on one with a backup it changes only what it names, and
         * its functions take descriptions as the element's own do (patterns laid over, queue patterns in place, clear).
         * If mode is set to Validate, the block is checked, but nothing changes.
         */
        void setBackup(const nlohmann::json& block, Mode mode = Mode::Execute);

        bool hasBackup() const { return backup_ != nullptr; }

        void addObserver(std::shared_ptr<MonitoredPath> path) {
            observers_.push_back(path);
        }

        void setAvailable(bool available);

        bool isAvailable() const { return available_; }

        /**
         * Live state of the element: availability and the internal state of its delay, drop and corruption functions
         * (Markov state, next transition, last departure of a FIFO channel, ...), and under "integrity_contingencies"
         * the contingencies laid over its corruption functions (the pattern and the state of its function).
         * Configuration is in getElementConfig().
         */
        nlohmann::json getElementState() const;

        /**
         * Derive the seed of this element from the simulation seed and the element name with a stable hash, so that
         * two runs with the same configuration and seed give the same results with the same standard library.
         */
        void setSeed(uint64_t simulation_seed, const std::string& name) {
            seed_ = ifm::deriveSeed(simulation_seed, name);
        }

        /** Seed of the k-th independent random stream of this element. */
        uint64_t streamSeed(uint64_t k) const {
            return ifm::splitmix64(seed_ + k);
        }

        /**
         * Guards the state of all elements (functions and availability). Held by the simulation thread while it
         * propagates a message or updates an availability, and by any thread that reads or changes characteristics.
         * Recursive: a change of availability emits a CG, which is propagated at once on the simulation thread.
         */
        static std::recursive_mutex& stateMutex();

        /**
         * Re-arm the orchestrator callbacks of the element: the one that tracks the availability process of the drop
         * function (if any), the one that removes a contingency at its end and the one that lets go what it holds.
         * Called after deserialisation (callbacks are not part of the dump).
         */
        void rescheduleAvailabilityProcess();

        /**
         * The graph the element is part of. An element of a graph turns holding on for its delay function: a message
         * that the function holds (the pause of a queue that a command may still end or move) is kept by the element,
         * and goes on along its path from the element, through the graph, when the function gives it its time.
         */
        void setGraph(NetworkGraph* graph, graaf::vertex_id_t from, graaf::vertex_id_t to, bool link) {
            graph_ = graph;
            vertex_from_ = from;
            vertex_to_ = to;
            link_ = link;
        }

        /** What injectedMessageArrives() changed in the delay functions of the element. */
        struct InjectedArrival {
            DelayFunction::Simulation own;
            DelayFunction::Simulation backup;
        };

        /**
         * An injected message (MessageInjection.h) reaches the element (NetworkGraph::appliesInjected), just before the
         * element applies its functions to it: the delay functions of the element, its own and its backup's, see the
         * messages one by one for the arrivals before 'until', its arrival + NetworkGraph::kInjectedSimulatedFor
         * (DelayFunction::simulateUntil). 'now' is the instant it is sent or released at.
         */
        InjectedArrival injectedMessageArrives(double until, double now);

        /** Once the element applied it: the delay function it did not enter is left as it was (DelayFunction::undoUnlessEntered). */
        void injectedMessageApplied(const InjectedArrival& told);

        /**
         * A message injected at this node, that an element held, whose path ends: the contingency of the node whose
         * identity it carries (MessageInjection::identity), if it is still on the node, is told what became of it.
         */
        void injectedMessageEnded(uint64_t injection, ifm::MessageInjection::Outcome outcome);

        /**
         * The messages per second of the contingencies of the node that inject messages, in force or to come (those that
         * a contingency end has not removed yet are counted); those whose window ends after 'after' only, if it is
         * given. In the units of MessageInjection::unitsOf().
         */
        int64_t injectedUnits(double after = -std::numeric_limits<double>::infinity()) const;

        /** The same, without 'after', as injectionsChanged() kept it. */
        int64_t injectedUnitsKept() const { return injected_units_; }

        /** Messages the element holds. */
        size_t heldMessages() const { return holding_ ? holding_->held.size() + holding_->leaving.size() : 0; }
        /** Room kept for held messages (tests): none once nothing is held. */
        size_t heldCapacity() const { return holding_ ? holding_->held.capacity() + holding_->leaving.capacity() : 0; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(delay_function_, drop_function_, corruption_functions_, seed_, observers_, available_, delay_function_config_, drop_function_config_, corruption_function_configs_, availability_generation_,
               configured_corruption_functions_, contingencies_applied_, contingency_generation_, holding_, backup_);
        }

    protected:
        template <typename T>
        bool genericApply(T& info) {
            if (backup_) [[unlikely]] {
                if (backup_->carries(info.time_received)) return applyThroughBackup(info);
            }
            if (drop_function_) {
                bool dropped = (*drop_function_)->drops(info, std::is_base_of_v<ControlReceived, T>);
                if (dropped) {
                    return 1;
                }
            }

            if (delay_function_) {
                [[maybe_unused]] double time_before = info.time_received;
                if ((*delay_function_)->applyWithLoss(info)) {
                    if (may_hold_) return keepIfHeld(info);  // held, or lost
                    return 1;  // lost by the delay function (e.g. buffer overflow of a queue)
                }
                assert(info.time_received >= time_before && "A delay function must never move time_received backwards");
            }

            return applyCorruptionFunctions(info);
        }

        /**
         * The corruption functions, in the order of the list (corrupt()). An element without corruption functions runs
         * nothing more than the test of its list: the loop is out of line, so that the code of such an element is the
         * one it had before a function could lose a message.
         */
        template <typename T>
        [[gnu::always_inline]] inline bool applyCorruptionFunctions(T& info) {
            if (corruption_functions_.empty()) return 0;
            return corrupt(info);
        }

        /**
         * The corruption functions of the element, in the order of the list. One of them may lose the message at the
         * element (message_mark::kLost on the mark of the message in progress): no later function sees it, and the
         * element returns 1 (lost) as for its drop function.
         */
        [[gnu::noinline]] bool corrupt(MeasurementReceived& info);
        [[gnu::noinline]] bool corrupt(ControlReceived& info);

        /** A message that a corruption function lost at the element. Returns 1 (lost). */
        [[gnu::noinline, gnu::cold]] bool lostHere(const InformationReceived& info);

        std::optional<std::shared_ptr<DelayFunction>> delay_function_;
        std::optional<std::shared_ptr<DropFunction>> drop_function_;
        // The functions the element is configured with, then the contingencies laid over them, oldest first
        std::vector<std::shared_ptr<CorruptionFunction>> corruption_functions_;
        uint64_t seed_ = 0;

        /**
         * What a node does after the functions of the element for a message that goes on (CommunicationNode, RTU):
         * called for a message the element held, when it lets it go.
         */
        virtual void afterRelease(MeasurementReceived& info) { (void) info; }
        virtual void afterRelease(ControlReceived& info) { (void) info; }

    private:
        /** What an element keeps once it has held a message: made then, and kept (the generation goes on). */
        struct Holding {
            std::vector<HeldMessage> held;     // in the order the delay function held them
            std::vector<HeldMessage> leaving;  // given their time already, leaving at the next release
            uint64_t release_generation = 0;   // Invalidates the callback armed for a release
            double release_at = std::numeric_limits<double>::infinity();  // time of the callback armed, if any

            template<class Archive>
            void serialize(Archive& ar) {
                ar(held, leaving);
            }
        };

        [[gnu::noinline, gnu::cold]] Holding& holding() {
            if (!holding_) holding_ = std::make_unique<Holding>();
            return *holding_;
        }

        /** A message that the delay function did not deliver: kept if it was held. Returns 1 (not delivered now). */
        [[gnu::noinline, gnu::cold]] bool keepIfHeld(const MeasurementReceived& info);
        [[gnu::noinline, gnu::cold]] bool keepIfHeld(const ControlReceived& info);

        /** After a change of the delay function: whether it may hold, and a release at once if the element holds messages. */
        void afterDelayChange();

        /** The messages held leave now: the delay function that held them is replaced. */
        void letGo();

        /** Arm the orchestrator callback that lets go what the element holds at 'at'; the one armed before is void. */
        void armRelease(double at);

        /** Orchestrator callback: the messages whose time is known leave the element, in order of time; then re-arm. */
        void onRelease(uint64_t generation);

        /** A message leaves the element at its time_received: the corruption functions, the node, then its path. */
        void carryOn(HeldMessage& message);

        /** carryOn() for a message injected at a node (message_mark::kForged), on its own walk (NetworkGraph::carryOnInjected). */
        template <class T>
        [[gnu::noinline, gnu::cold]] void carryOnInjected(HeldMessage& message);

        /** Where the element is on a path: the index of the node, or of the node the link starts from. */
        uint32_t positionIn(const std::vector<graaf::vertex_id_t>& path) const;

        void notifyObservers();

        /** A message that the backup carries: its functions instead of the element's delay and drop functions. */
        [[gnu::noinline]] bool applyThroughBackup(MeasurementReceived& info);
        [[gnu::noinline]] bool applyThroughBackup(ControlReceived& info);

        /** The availability of the element's own drop function (the primary) at the clock has been read. */
        void setPrimaryAvailable(bool up);

        /** After a change of the primary or of the backup: the carrying interval, the callback and the availability. */
        void updateBackup();

        /** Arm the orchestrator callback for the end of the switchover or a change of the backup's drop function. */
        void armBackupCheck();

        /** Orchestrator callback: availability of the backup at the clock, and re-arm. */
        void onBackupCheck(uint64_t generation);

        /** Seed of the k-th random stream of the backup (1: delay function, 2: drop function). */
        uint64_t backupSeed(uint64_t k) const {
            return ifm::splitmix64(ifm::splitmix64(seed_ ^ ifm::fnv1a64("backup")) + k);
        }

        /** Arm the orchestrator callback for the next transition of the availability process of the drop function. */
        void armAvailabilityCheck();

        /** Orchestrator callback: update availability from the drop function's process and re-arm. */
        void onAvailabilityCheck(uint64_t generation);

        /** Arm the orchestrator callback for the earliest end of a contingency (if any); the one armed before is void. */
        void armContingencyEnd();

        /** Orchestrator callback: remove the contingencies that are over and re-arm. */
        void onContingencyEnd(uint64_t generation);

        /**
         * The contingencies of the node that inject messages (MessageInjection.h), with the path of their messages,
         * found again after each change of the list of corruption functions; then the callback of the next message
         * is armed. Not part of the dump: found again after a restore (rescheduleAvailabilityProcess()).
         */
        void injectionsChanged();

        /** Arm the orchestrator callback for the next injected message (if any); the one armed before is void. */
        void armInjection();

        /** Orchestrator callback: the injected messages whose time has come are sent, in the order of the list; re-arm. */
        void onInjection(uint64_t generation);

        std::vector<std::shared_ptr<MonitoredPath>> observers_;
        bool available_ = true;
        uint64_t availability_generation_ = 0;  // Invalidates callbacks scheduled for a previous drop function
        nlohmann::json delay_function_config_ = {};
        nlohmann::json drop_function_config_ = {};
        std::vector<nlohmann::json> corruption_function_configs_;  // one per corruption function, in the same order
        size_t configured_corruption_functions_ = 0;  // the first ones are configured, the following ones are contingencies
        uint64_t contingencies_applied_ = 0;          // contingencies laid over the element so far: each has its own random stream
        uint64_t contingency_generation_ = 0;         // Invalidates the callback armed for the end of a contingency
        // Messages held (DelayFunction::setHolding), last so that the members read on the message path keep their place
        bool may_hold_ = false;                       // the delay function may hold a message
        bool link_ = false;                           // a link (setGraph(), not dumped)
        NetworkGraph* graph_ = nullptr;               // not part of the dump: set by the graph
        std::unique_ptr<Holding> holding_;            // made when the element first holds a message (holding())
        graaf::vertex_id_t vertex_from_ = 0;          // the node, or the two ends of the link (setGraph(), not dumped)
        graaf::vertex_id_t vertex_to_ = 0;
        // The backup path, if any: after the members read on the message path, which keep their place
        std::unique_ptr<BackupPath> backup_;
        uint64_t backup_generation_ = 0;              // Invalidates the callback armed for the backup (not dumped)
        // The contingencies that inject messages at the node (injectionsChanged()): made when the node first has one;
        // not dumped, found again after a restore
        struct Injections {
            struct Flow {
                std::shared_ptr<CorruptionFunction> kept;   // the contingency, kept alive while the flow lists it
                ifm::MessageInjection* injection;           // the same
                std::vector<graaf::vertex_id_t> path;       // of its messages
            };
            std::vector<Flow> flows;                        // in the order of the list
            uint64_t generation = 0;                        // Invalidates the callback armed for the next message
        };
        std::unique_ptr<Injections> injections_;
        int64_t injected_units_ = 0;  // injectedUnitsKept() (not dumped: recomputed at load)
};
SER20_REGISTER_TYPE(CommunicationElement);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(CommunicationElement);

class MonitoredPath : public std::enable_shared_from_this<MonitoredPath> {
    public:
        /**
         * Creates a MonitoredPath between source and destination.
         * Whenever, the path becomes available (i.e. all elements of the path are available, this includes communication links in both directions)
         * a CG (contrôle général) is sent from source to destination.
         * The destination is expected to resend all the TSes it has in memory when receiving a CG.
         * Always created as a shared_ptr as MonitoredPaths require shared_from_this.
         */
        static std::shared_ptr<MonitoredPath> create(const std::string& source, const std::string& destination, NetworkGraph& network_graph) {
            auto monitored_path = std::shared_ptr<MonitoredPath>(
                new MonitoredPath(source, destination, network_graph)
            );
            monitored_path->init(network_graph);
            return monitored_path;
        }
        MonitoredPath() = default;  // Default constructor needed for deserialization

        void onElementAvailabilityChanged() {
            updateAvailability();
        }

        bool isAvailable() const { return available_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(destination_, path_, available_, elements_);
        }

    private:
        // Private constructor to ensure MonitoredPath is always created as a shared_ptr
        MonitoredPath(const std::string& source, const std::string& destination, NetworkGraph& network_graph);
        // Two-part construction as shared_from_this() can only be called after the constructor has returned
        void init(NetworkGraph& network_graph);

        void updateAvailability();

        std::string destination_;
        std::vector<graaf::vertex_id_t> path_;
        bool available_;
        std::vector<std::shared_ptr<CommunicationElement>> elements_;
};

#endif // COMMUNICATION_ELEMENTS_H
