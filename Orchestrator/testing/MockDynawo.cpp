/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/*
 * Dynawo mock, used to run the orchestrator natively and at any throughput (benchmark, TSan).
 * Set it as master.myEnvDynawo_path: it takes the same arguments ("jobs -i <jobs file>"), reads the same jobs and curves
 * files, and speaks the same ZMQ protocol (DYNZmqInputChannel, DYNZmqOutputChannel, DYNOutputDispatcher).
 *
 * The published values are random:
 *  - discrete curves (name ending with "_state_value") are 1 or 2. At each step, MOCK_DYNAWO_CHANGE_RATE (default: 0)
 *    times the number of discrete curves are toggled, picked with a fixed seed.
 *  - all other curves are continuous, and have a new value at each step.
 * An action on an event with the same name as a curve sets the value of that curve, and is echoed in the timeline.
 */

#include <nlohmann/json.hpp>
#include <pugixml.hpp>
#include <zmq.hpp>
#include <zmq_addon.hpp>

#include <poll.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

pugi::xml_node findNode(const pugi::xml_node& root, const std::string& tag) {
    auto node = root.select_node((".//*[local-name()='" + tag + "']").c_str()).node();
    if (!node) {
        throw std::runtime_error("No <" + tag + "> in the jobs file");
    }
    return node;
}

pugi::xml_document loadXml(const std::filesystem::path& path) {
    pugi::xml_document doc;
    if (auto result = doc.load_file(path.c_str()); !result) {
        throw std::runtime_error("Failed to read " + path.string() + ": " + result.description());
    }
    return doc;
}

struct Job {
    explicit Job(const std::filesystem::path& jobs_file) {
        auto doc = loadXml(jobs_file);
        start_time = findNode(doc, "simulation").attribute("startTime").as_double();
        step = findNode(doc, "interactiveSettings").attribute("couplingTimeStep").as_double();
        if (step <= 0) {
            throw std::runtime_error("couplingTimeStep must be strictly positive");
        }

        for (auto match : doc.select_nodes("//*[local-name()='channel']")) {
            auto channel = match.node();
            std::string kind = channel.attribute("kind").value();
            (kind == "INPUT" ? input_endpoint : output_endpoint) = channel.attribute("endpoint").value();
        }
        for (auto match : doc.select_nodes("//*[local-name()='stream']")) {
            std::string data = match.node().attribute("data").value();
            timeline |= data == "TIMELINE";
            constraints |= data == "CONSTRAINTS";
        }

        std::filesystem::path curves_file = jobs_file.parent_path() / findNode(doc, "curves").attribute("inputFile").value();
        auto curves_doc = loadXml(curves_file);
        for (auto match : curves_doc.select_nodes("//*[local-name()='curve']")) {
            auto curve = match.node();
            curve_names.push_back(std::string(curve.attribute("model").value()) + "_" + curve.attribute("variable").value());
        }
    }

    double start_time = 0;
    double step = 0;
    std::string input_endpoint;
    std::string output_endpoint;
    bool timeline = false;
    bool constraints = false;
    std::vector<std::string> curve_names;
};

class Curves {
    public:
        Curves(const std::vector<std::string>& names, double change_rate): values_(names.size() + 1) {
            for (size_t i = 0; i < names.size(); i++) {
                size_t index = i + 1;  // Index 0 is the time
                index_by_name_[names[i]] = index;
                if (names[i].ends_with("_state_value")) {
                    discrete_.push_back(index);
                    values_[index] = 2;  // Closed
                } else {
                    continuous_.push_back({index, 100.0 + static_cast<double>(i % 100)});
                }
            }
            changes_per_step_ = static_cast<size_t>(std::llround(change_rate * static_cast<double>(discrete_.size())));
        }

        const std::vector<double>& step(double time) {
            values_[0] = time;
            for (const auto& [index, base] : continuous_) {
                values_[index] = base * (1 + 1e-3 * std::sin(time + static_cast<double>(index)));
            }
            // Partial Fisher-Yates shuffle, so that a curve is toggled at most once per step
            for (size_t i = 0; i < changes_per_step_; i++) {
                std::swap(discrete_[i], discrete_[i + rng_() % (discrete_.size() - i)]);
                double& value = values_[discrete_[i]];
                value = value == 1 ? 2 : 1;
            }
            return values_;
        }

        // action: <event name>,<parameter 1>,<value 1>[,<parameter 2>,<value 2>...]. Returns the event name
        std::string apply(const std::string& action) {
            std::istringstream stream(action);
            std::string name;
            std::string parameter;
            std::string value;
            std::getline(stream, name, ',');
            std::getline(stream, parameter, ',');
            std::getline(stream, value, ',');
            if (index_by_name_.contains(name) && parameter == "input_value") {
                values_[index_by_name_.at(name)] = std::stod(value);
            }
            return name;
        }

    private:
        std::vector<double> values_;
        std::vector<size_t> discrete_;
        std::vector<std::pair<size_t, double>> continuous_;
        std::unordered_map<std::string, size_t> index_by_name_;
        size_t changes_per_step_ = 0;
        std::mt19937_64 rng_{42};
};

template <typename Buffer>
void publish(zmq::socket_t& socket, const std::string& topic, const Buffer& data) {
    socket.send(zmq::buffer(topic), zmq::send_flags::sndmore);
    socket.send(zmq::buffer(data), zmq::send_flags::none);
}

// Returns false if the orchestrator died (the mock would otherwise outlive it and keep the ports): it reads the standard output
bool waitForMessage(zmq::socket_t& socket) {
    zmq::pollitem_t items[] = {{static_cast<void*>(socket), 0, ZMQ_POLLIN, 0}};
    while (!zmq::poll(items, 1, std::chrono::milliseconds(1000))) {
        pollfd standard_output = {STDOUT_FILENO, POLLOUT, 0};  // Without POLLOUT, macOS does not report the closed pipe
        if (::poll(&standard_output, 1, 0) > 0 && (standard_output.revents & (POLLERR | POLLHUP)) != 0) return false;
    }
    return true;
}

void run(const std::filesystem::path& jobs_file) {
    const char* change_rate = std::getenv("MOCK_DYNAWO_CHANGE_RATE");

    Job job(jobs_file);
    Curves curves(job.curve_names, change_rate == nullptr ? 0 : std::stod(change_rate));

    zmq::context_t context;
    zmq::socket_t input(context, zmq::socket_type::rep);
    // XPUB is a PUB that also receives the subscriptions: the names are only sent once, so they must not be sent too early
    zmq::socket_t output(context, zmq::socket_type::xpub);
    output.bind(job.output_endpoint);
    input.bind(job.input_endpoint);

    std::vector<std::string> expected_topics = {"curves_names", "curves_values"};
    if (job.timeline) expected_topics.push_back("timeline");
    if (job.constraints) expected_topics.push_back("constraints");
    while (!expected_topics.empty()) {
        if (!waitForMessage(output)) return;
        zmq::message_t subscription;
        (void) output.recv(subscription);
        std::erase(expected_topics, subscription.to_string().substr(1));  // First byte: 1 = subscribe, 0 = unsubscribe
    }

    std::string names = "time\n";
    for (const auto& name : job.curve_names) {
        names += name + "\n";
    }
    publish(output, "curves_names", names);
    std::cout << "Mock Dynawo: " << job.curve_names.size() << " curves" << std::endl;

    auto timeline = nlohmann::json::array();
    unsigned long step_index = 0;
    while (waitForMessage(input)) {
        std::vector<zmq::message_t> parts;
        (void) zmq::recv_multipart(input, std::back_inserter(parts));
        const std::string header = parts.front().to_string();

        if (header == "action") {
            const double time = job.start_time + static_cast<double>(step_index) * job.step;
            for (auto part = parts.begin() + 1; part != parts.end(); part++) {
                std::string name = curves.apply(part->to_string());
                timeline.push_back({{"time", time}, {"modelName", name}, {"message", "Mock action"}});
            }
            input.send(zmq::str_buffer("action received"));
        } else if (header == "step") {
            input.send(zmq::str_buffer("step trigger received"));
            step_index++;
            publish(output, "curves_values", curves.step(job.start_time + static_cast<double>(step_index) * job.step));
            if (job.timeline) publish(output, "timeline", timeline.dump());
            if (job.constraints) publish(output, "constraints", std::string("[]"));
            timeline.clear();
        } else {
            input.send(zmq::str_buffer("stop received"));
            return;
        }
    }
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc != 4 || std::string(argv[1]) != "jobs" || std::string(argv[2]) != "-i") {
        std::cerr << "Usage: " << argv[0] << " jobs -i <jobs file>" << std::endl;
        return 1;
    }
    try {
        run(argv[3]);
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << std::endl;  // "Error" makes the orchestrator log it as critical
        return 1;
    }
    return 0;
}
