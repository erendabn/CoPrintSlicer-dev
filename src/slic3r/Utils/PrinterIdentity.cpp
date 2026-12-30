#include "PrinterIdentity.hpp"

#include <cctype>
#include <string>

namespace Slic3r {

namespace {

std::string compact_alnum_lower(const std::string &value)
{
    std::string out;
    out.reserve(value.size());
    for (unsigned char ch : value) {
        if (std::isalnum(ch))
            out += static_cast<char>(std::tolower(ch));
    }
    return out;
}

std::string to_lower_ascii(const std::string &value)
{
    std::string out = value;
    for (char &ch : out)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

bool has_quadro_extruders(const PrinterIdentityInput &input)
{
    return input.has_extruder1 && input.has_extruder2 && input.has_extruder3;
}

} // namespace

CoprintInfoOutcome coprint_info_outcome_from_http(unsigned status, bool request_failed)
{
    if (status == 404)
        return CoprintInfoOutcome::NotFound;
    if (request_failed || status == 0 || status >= 500)
        return CoprintInfoOutcome::Failed;
    if (status == 200)
        return CoprintInfoOutcome::Ok;
    return CoprintInfoOutcome::Failed;
}

bool printer_identity_manufacturer_is_coprint(const std::string &manufacturer)
{
    return compact_alnum_lower(manufacturer).find("coprint") != std::string::npos;
}

PrinterIdentityKind printer_identity_from_model_text(const std::string &text)
{
    const std::string lower = to_lower_ascii(text);
    if (lower.find("quadro") != std::string::npos ||
        lower.find("quadorya") != std::string::npos ||
        lower.find("quado") != std::string::npos)
        return PrinterIdentityKind::Quadro;
    if (lower.find("chromaset") != std::string::npos ||
        lower.find("chroma set") != std::string::npos ||
        lower.find("chromahead") != std::string::npos ||
        lower.find("chroma") != std::string::npos)
        return PrinterIdentityKind::ChromaSet;
    return PrinterIdentityKind::Unknown;
}

const char *printer_identity_model_id(PrinterIdentityKind identity)
{
    switch (identity) {
    case PrinterIdentityKind::Quadro:
        return "Co_Print_Quadro";
    case PrinterIdentityKind::ChromaSet:
        return "Co_Print_ChromaSet";
    case PrinterIdentityKind::Unknown:
        break;
    }
    return "";
}

bool printer_identity_is_definite(PrinterIdentityKind identity)
{
    return identity == PrinterIdentityKind::Quadro || identity == PrinterIdentityKind::ChromaSet;
}

void printer_identity_note_object(const std::string &object_name, PrinterIdentityInput &input)
{
    if (object_name == "extruder")
        input.has_extruder = true;
    else if (object_name == "extruder1")
        input.has_extruder1 = true;
    else if (object_name == "extruder2")
        input.has_extruder2 = true;
    else if (object_name == "extruder3")
        input.has_extruder3 = true;
}

PrinterIdentityKind resolve_printer_identity(const PrinterIdentityInput &input)
{
    if (input.info_outcome == CoprintInfoOutcome::Ok && input.info_manufacturer_is_coprint) {
        const PrinterIdentityKind from_model = printer_identity_from_model_text(input.info_model);
        if (printer_identity_is_definite(from_model))
            return from_model;
    }

    // Timeout, connection failure, 5xx, and parse errors stay unknown.
    if (input.info_outcome == CoprintInfoOutcome::Failed)
        return PrinterIdentityKind::Unknown;
    // A successful info response from another manufacturer is not a Co Print printer.
    if (input.info_outcome == CoprintInfoOutcome::Ok && !input.info_manufacturer_is_coprint)
        return PrinterIdentityKind::Unknown;

    if (!input.moonraker_answered || !input.klippy_ready || !input.objects_list_available)
        return PrinterIdentityKind::Unknown;

    if (has_quadro_extruders(input))
        return PrinterIdentityKind::Quadro;
    return PrinterIdentityKind::Unknown;
}

PrinterAddDecision printer_add_decision(const PrinterIdentityInput &input)
{
    PrinterAddDecision decision;
    decision.identity = resolve_printer_identity(input);
    if (decision.identity == PrinterIdentityKind::Quadro) {
        decision.accept = true;
        decision.reject = PrinterAddReject::None;
        return decision;
    }

    decision.accept = false;
    if (!input.moonraker_answered || input.info_outcome == CoprintInfoOutcome::Failed)
        decision.reject = PrinterAddReject::Unreachable;
    else if (decision.identity == PrinterIdentityKind::ChromaSet ||
             input.info_outcome == CoprintInfoOutcome::NotFound ||
             (input.info_outcome == CoprintInfoOutcome::Ok && !input.info_manufacturer_is_coprint))
        decision.reject = PrinterAddReject::NotCompatible;
    else
        decision.reject = PrinterAddReject::NotReady;
    return decision;
}

std::string registered_printer_type_after(const std::string &saved_type, PrinterIdentityKind resolved)
{
    if (!printer_identity_is_definite(resolved))
        return saved_type;
    return printer_identity_model_id(resolved);
}

bool registered_printer_type_changed(const std::string &saved_type, PrinterIdentityKind resolved)
{
    if (!printer_identity_is_definite(resolved))
        return false;
    return saved_type != printer_identity_model_id(resolved);
}

} // namespace Slic3r
