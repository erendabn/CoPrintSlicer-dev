#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/DeviceCore/DevConfigUtil.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"
#include "slic3r/Utils/NetworkAgentFactory.hpp"
#include "slic3r/Utils/OrcaPrinterAgent.hpp"
#include "slic3r/Utils/PrinterIdentity.hpp"
#include "libslic3r/AppConfig.hpp"

#include <nlohmann/json.hpp>

#include <memory>
#include <string>

using namespace Slic3r;

namespace {

PrinterIdentityInput moonraker_ready()
{
    PrinterIdentityInput input;
    input.moonraker_answered = true;
    input.klippy_ready       = true;
    input.objects_list_available = true;
    return input;
}

class TestPrinterAgent final : public OrcaPrinterAgent
{
public:
    explicit TestPrinterAgent(std::string id)
        : OrcaPrinterAgent(""), m_info{std::move(id), "Identity Test Agent", "1.0", "test agent"}
    {
    }

    AgentInfo get_agent_info() override { return m_info; }

private:
    AgentInfo m_info;
};

std::string alive_json(const std::string &dev_id, const std::string &dev_type)
{
    nlohmann::json payload;
    payload["dev_name"]     = "Saved printer";
    payload["dev_id"]       = dev_id;
    payload["dev_ip"]       = dev_id;
    payload["dev_type"]     = dev_type;
    payload["dev_signal"]   = "0";
    payload["connect_type"] = "lan";
    payload["bind_state"]   = "free";
    return payload.dump();
}

} // namespace

TEST_CASE("Printer identity uses the Co Print info model before the extruder list", "[PrinterIdentity]")
{
    PrinterIdentityInput input = moonraker_ready();
    input.info_outcome                   = CoprintInfoOutcome::Ok;
    input.info_manufacturer_is_coprint   = true;
    input.info_model                     = "Co Print Quadro";
    input.has_extruder                   = true;

    CHECK(resolve_printer_identity(input) == PrinterIdentityKind::Quadro);
}

TEST_CASE("Printer identity stays unknown when the info request fails", "[PrinterIdentity]")
{
    PrinterIdentityInput input = moonraker_ready();
    input.info_outcome = CoprintInfoOutcome::Failed;
    input.has_extruder = true;
    input.has_extruder1 = true;

    CHECK(resolve_printer_identity(input) == PrinterIdentityKind::Unknown);
}

TEST_CASE("Printer identity stays unknown when Moonraker does not answer", "[PrinterIdentity]")
{
    PrinterIdentityInput input;
    input.info_outcome           = CoprintInfoOutcome::NotFound;
    input.klippy_ready           = true;
    input.objects_list_available = true;
    input.has_extruder           = true;

    CHECK(resolve_printer_identity(input) == PrinterIdentityKind::Unknown);
}

TEST_CASE("Printer identity stays unknown for a ready single extruder after info 404", "[PrinterIdentity]")
{
    PrinterIdentityInput input = moonraker_ready();
    input.info_outcome = CoprintInfoOutcome::NotFound;
    input.has_extruder = true;

    CHECK(resolve_printer_identity(input) == PrinterIdentityKind::Unknown);
}

TEST_CASE("Printer identity stays unknown when info is 404 and Klipper is not ready", "[PrinterIdentity]")
{
    PrinterIdentityInput input = moonraker_ready();
    input.info_outcome = CoprintInfoOutcome::NotFound;
    input.klippy_ready = false;
    input.has_extruder = true;

    CHECK(resolve_printer_identity(input) == PrinterIdentityKind::Unknown);
}

TEST_CASE("Printer identity stays unknown for four extruders after info 404", "[PrinterIdentity]")
{
    PrinterIdentityInput input = moonraker_ready();
    input.info_outcome  = CoprintInfoOutcome::NotFound;
    input.has_extruder  = true;
    input.has_extruder1 = true;
    input.has_extruder2 = true;
    input.has_extruder3 = true;

    CHECK(resolve_printer_identity(input) == PrinterIdentityKind::Unknown);
    const PrinterAddDecision decision = printer_add_decision(input);
    CHECK_FALSE(decision.accept);
    CHECK(decision.reject == PrinterAddReject::NotCompatible);
}

TEST_CASE("HTTP 404 from the info request is a missing endpoint", "[PrinterIdentity]")
{
    CHECK(coprint_info_outcome_from_http(404, true) == CoprintInfoOutcome::NotFound);
    CHECK(coprint_info_outcome_from_http(0, true) == CoprintInfoOutcome::Failed);
    CHECK(coprint_info_outcome_from_http(500, true) == CoprintInfoOutcome::Failed);
    CHECK(coprint_info_outcome_from_http(200, false) == CoprintInfoOutcome::Ok);
}

TEST_CASE("Printer identity uses all four extruders when the info model is missing", "[PrinterIdentity]")
{
    PrinterIdentityInput input = moonraker_ready();
    input.info_outcome                 = CoprintInfoOutcome::Ok;
    input.info_manufacturer_is_coprint = true;
    input.has_extruder                 = true;
    input.has_extruder1                = true;
    input.has_extruder2                = true;
    input.has_extruder3                = true;

    CHECK(resolve_printer_identity(input) == PrinterIdentityKind::Quadro);
}

TEST_CASE("Printer identity stays unknown when the info manufacturer is not Co Print", "[PrinterIdentity]")
{
    PrinterIdentityInput input = moonraker_ready();
    input.info_outcome                 = CoprintInfoOutcome::Ok;
    input.info_manufacturer_is_coprint = false;
    input.info_model                   = "Generic Klipper";
    input.has_extruder                 = true;
    input.has_extruder1                = true;
    input.has_extruder2                = true;
    input.has_extruder3                = true;

    CHECK(resolve_printer_identity(input) == PrinterIdentityKind::Unknown);
    const PrinterAddDecision decision = printer_add_decision(input);
    CHECK_FALSE(decision.accept);
    CHECK(decision.reject == PrinterAddReject::NotCompatible);
}

TEST_CASE("Empty and Moonraker printer types stay unknown", "[PrinterIdentity]")
{
    CHECK(_parse_printer_type("").empty());
    CHECK(_parse_printer_type("Moonraker").empty());
    CHECK(_parse_printer_type("Co_Print_Quadro") == "Co_Print_Quadro");
    CHECK(_parse_printer_type("Co_Print_ChromaSet") == "Co_Print_ChromaSet");
    CHECK(_parse_printer_type("BL-P001") == "BL-P001");
}

TEST_CASE("An unknown add decision does not accept the printer", "[PrinterIdentity]")
{
    PrinterIdentityInput unreachable;
    const PrinterAddDecision unreachable_decision = printer_add_decision(unreachable);
    CHECK_FALSE(unreachable_decision.accept);
    CHECK(unreachable_decision.reject == PrinterAddReject::Unreachable);

    PrinterIdentityInput missing_not_ready = moonraker_ready();
    missing_not_ready.info_outcome = CoprintInfoOutcome::NotFound;
    missing_not_ready.klippy_ready = false;
    missing_not_ready.has_extruder = true;
    const PrinterAddDecision missing_not_ready_decision = printer_add_decision(missing_not_ready);
    CHECK_FALSE(missing_not_ready_decision.accept);
    CHECK(missing_not_ready_decision.reject == PrinterAddReject::NotCompatible);

    PrinterIdentityInput not_ready = moonraker_ready();
    not_ready.info_outcome                 = CoprintInfoOutcome::Ok;
    not_ready.info_manufacturer_is_coprint = true;
    not_ready.klippy_ready                 = false;
    const PrinterAddDecision not_ready_decision = printer_add_decision(not_ready);
    CHECK_FALSE(not_ready_decision.accept);
    CHECK(not_ready_decision.reject == PrinterAddReject::NotReady);

    PrinterIdentityInput foreign = moonraker_ready();
    foreign.info_outcome                 = CoprintInfoOutcome::Ok;
    foreign.info_manufacturer_is_coprint = false;
    foreign.info_model                   = "Other";
    foreign.has_extruder                 = true;
    const PrinterAddDecision foreign_decision = printer_add_decision(foreign);
    CHECK_FALSE(foreign_decision.accept);
    CHECK(foreign_decision.reject == PrinterAddReject::NotCompatible);

    PrinterIdentityInput quadro = moonraker_ready();
    quadro.info_outcome                 = CoprintInfoOutcome::Ok;
    quadro.info_manufacturer_is_coprint = true;
    quadro.info_model                   = "Quadro";
    const PrinterAddDecision quadro_decision = printer_add_decision(quadro);
    CHECK(quadro_decision.accept);
    CHECK(quadro_decision.identity == PrinterIdentityKind::Quadro);

    PrinterIdentityInput missing_info = moonraker_ready();
    missing_info.info_outcome = CoprintInfoOutcome::NotFound;
    missing_info.has_extruder = true;
    const PrinterAddDecision missing_info_decision = printer_add_decision(missing_info);
    CHECK_FALSE(missing_info_decision.accept);
    CHECK(missing_info_decision.reject == PrinterAddReject::NotCompatible);

    PrinterIdentityInput chromaset = moonraker_ready();
    chromaset.info_outcome                 = CoprintInfoOutcome::Ok;
    chromaset.info_manufacturer_is_coprint = true;
    chromaset.info_model                   = "Co Print ChromaSet";
    const PrinterAddDecision chromaset_decision = printer_add_decision(chromaset);
    CHECK_FALSE(chromaset_decision.accept);
    CHECK(chromaset_decision.identity == PrinterIdentityKind::ChromaSet);
    CHECK(chromaset_decision.reject == PrinterAddReject::NotCompatible);
}

TEST_CASE("Add accepts only a Quadro identity", "[PrinterIdentity]")
{
    PrinterIdentityInput quadro = moonraker_ready();
    quadro.info_outcome                 = CoprintInfoOutcome::Ok;
    quadro.info_manufacturer_is_coprint = true;
    quadro.info_model                   = "Quadro";
    CHECK(printer_add_decision(quadro).accept);

    PrinterIdentityInput chromaset = moonraker_ready();
    chromaset.info_outcome                 = CoprintInfoOutcome::Ok;
    chromaset.info_manufacturer_is_coprint = true;
    chromaset.info_model                   = "ChromaSet";
    CHECK_FALSE(printer_add_decision(chromaset).accept);

    PrinterIdentityInput fallback_quadro = moonraker_ready();
    fallback_quadro.info_outcome                 = CoprintInfoOutcome::Ok;
    fallback_quadro.info_manufacturer_is_coprint = true;
    fallback_quadro.has_extruder                 = true;
    fallback_quadro.has_extruder1                = true;
    fallback_quadro.has_extruder2                = true;
    fallback_quadro.has_extruder3                = true;
    CHECK(printer_add_decision(fallback_quadro).accept);
    CHECK(printer_add_decision(fallback_quadro).identity == PrinterIdentityKind::Quadro);

    PrinterIdentityInput missing_four = moonraker_ready();
    missing_four.info_outcome  = CoprintInfoOutcome::NotFound;
    missing_four.has_extruder  = true;
    missing_four.has_extruder1 = true;
    missing_four.has_extruder2 = true;
    missing_four.has_extruder3 = true;
    CHECK_FALSE(printer_add_decision(missing_four).accept);
    CHECK(printer_add_decision(missing_four).reject == PrinterAddReject::NotCompatible);
}

TEST_CASE("A registered Quadro stays Quadro when identity is unknown", "[PrinterIdentity][DeviceManager]")
{
    AppConfig config;
    auto agent = std::make_shared<TestPrinterAgent>(MOONRAKER_PRINTER_AGENT_ID);
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &config);

    BBLocalMachine machine;
    machine.dev_id       = "192.0.2.40:7125";
    machine.dev_ip       = machine.dev_id;
    machine.dev_name     = "Saved Quadro";
    machine.printer_type = "Co_Print_Quadro";
    REQUIRE(manager.insert_local_device(machine, "lan", "free", "", "access-code") != nullptr);

    manager.on_machine_alive(alive_json(machine.dev_id, "Moonraker"));

    MachineObject *object = manager.get_local_machine(machine.dev_id);
    REQUIRE(object != nullptr);
    CHECK(object->printer_type == "Co_Print_Quadro");
    REQUIRE(config.get_local_machines().count(machine.dev_id) == 1);
    CHECK(config.get_local_machines().at(machine.dev_id).printer_type == "Co_Print_Quadro");
    CHECK_FALSE(registered_printer_type_changed("Co_Print_Quadro", PrinterIdentityKind::Unknown));
    CHECK(registered_printer_type_after("Co_Print_Quadro", PrinterIdentityKind::Unknown) == "Co_Print_Quadro");

    PrinterIdentityInput missing_info = moonraker_ready();
    missing_info.info_outcome  = CoprintInfoOutcome::NotFound;
    missing_info.has_extruder  = true;
    missing_info.has_extruder1 = true;
    missing_info.has_extruder2 = true;
    missing_info.has_extruder3 = true;
    const PrinterIdentityKind resolved = resolve_printer_identity(missing_info);
    CHECK(resolved == PrinterIdentityKind::Unknown);
    CHECK(registered_printer_type_after("Co_Print_Quadro", resolved) == "Co_Print_Quadro");
    CHECK_FALSE(registered_printer_type_changed("Co_Print_Quadro", resolved));
}

TEST_CASE("A registered ChromaSet stays ChromaSet when identity is unknown", "[PrinterIdentity][DeviceManager]")
{
    AppConfig config;
    auto agent = std::make_shared<TestPrinterAgent>(MOONRAKER_PRINTER_AGENT_ID);
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &config);

    BBLocalMachine machine;
    machine.dev_id       = "192.0.2.43:7125";
    machine.dev_ip       = machine.dev_id;
    machine.dev_name     = "Saved ChromaSet";
    machine.printer_type = "Co_Print_ChromaSet";
    REQUIRE(manager.insert_local_device(machine, "lan", "free", "", "access-code") != nullptr);

    manager.on_machine_alive(alive_json(machine.dev_id, "Moonraker"));

    MachineObject *object = manager.get_local_machine(machine.dev_id);
    REQUIRE(object != nullptr);
    CHECK(object->printer_type == "Co_Print_ChromaSet");
    REQUIRE(config.get_local_machines().count(machine.dev_id) == 1);
    CHECK(config.get_local_machines().at(machine.dev_id).printer_type == "Co_Print_ChromaSet");
    CHECK_FALSE(registered_printer_type_changed("Co_Print_ChromaSet", PrinterIdentityKind::Unknown));
    CHECK(registered_printer_type_after("Co_Print_ChromaSet", PrinterIdentityKind::Unknown) == "Co_Print_ChromaSet");
}

TEST_CASE("A registered ChromaSet updates when identity resolves to Quadro", "[PrinterIdentity][DeviceManager]")
{
    AppConfig config;
    auto agent = std::make_shared<TestPrinterAgent>(MOONRAKER_PRINTER_AGENT_ID);
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &config);

    BBLocalMachine machine;
    machine.dev_id       = "192.0.2.41:7125";
    machine.dev_ip       = machine.dev_id;
    machine.dev_name     = "Saved ChromaSet";
    machine.printer_type = "Co_Print_ChromaSet";
    REQUIRE(manager.insert_local_device(machine, "lan", "free", "", "access-code") != nullptr);

    manager.on_machine_alive(alive_json(machine.dev_id, "Co_Print_Quadro"));

    MachineObject *object = manager.get_local_machine(machine.dev_id);
    REQUIRE(object != nullptr);
    CHECK(object->printer_type == "Co_Print_Quadro");
    REQUIRE(config.get_local_machines().count(machine.dev_id) == 1);
    CHECK(config.get_local_machines().at(machine.dev_id).printer_type == "Co_Print_Quadro");
}

TEST_CASE("An unknown discovery does not save a new printer", "[PrinterIdentity][DeviceManager]")
{
    AppConfig config;
    auto agent = std::make_shared<TestPrinterAgent>(MOONRAKER_PRINTER_AGENT_ID);
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &config);

    manager.on_machine_alive(alive_json("192.0.2.42:7125", "Moonraker"));

    CHECK(manager.get_local_machine("192.0.2.42:7125") == nullptr);
    CHECK(config.get_local_machines().empty());
}

TEST_CASE("A new ChromaSet discovery is not saved", "[PrinterIdentity][DeviceManager]")
{
    AppConfig config;
    auto agent = std::make_shared<TestPrinterAgent>(MOONRAKER_PRINTER_AGENT_ID);
    NetworkAgent network(nullptr, agent);
    DeviceManager manager(&network, false, &config);

    manager.on_machine_alive(alive_json("192.0.2.44:7125", "Co_Print_ChromaSet"));

    CHECK(manager.get_local_machine("192.0.2.44:7125") == nullptr);
    CHECK(config.get_local_machines().empty());
}
