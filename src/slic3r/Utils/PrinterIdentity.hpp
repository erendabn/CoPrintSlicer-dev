#pragma once

#include <string>

namespace Slic3r {

enum class CoprintInfoOutcome {
    Ok,
    NotFound,
    Failed
};

enum class PrinterIdentityKind {
    Unknown,
    Quadro,
    ChromaSet
};

enum class PrinterAddReject {
    None,
    Unreachable,
    NotReady,
    NotCompatible
};

struct PrinterIdentityInput {
    CoprintInfoOutcome info_outcome{CoprintInfoOutcome::Failed};
    bool               info_manufacturer_is_coprint{false};
    std::string        info_model;
    bool               moonraker_answered{false};
    bool               klippy_ready{false};
    bool               objects_list_available{false};
    bool               has_extruder{false};
    bool               has_extruder1{false};
    bool               has_extruder2{false};
    bool               has_extruder3{false};
};

struct PrinterAddDecision {
    bool                 accept{false};
    PrinterAddReject     reject{PrinterAddReject::Unreachable};
    PrinterIdentityKind  identity{PrinterIdentityKind::Unknown};
};

// Moonraker reports HTTP 404 through the request error path. A 404 is still NotFound.
CoprintInfoOutcome coprint_info_outcome_from_http(unsigned status, bool request_failed);

bool printer_identity_manufacturer_is_coprint(const std::string &manufacturer);

PrinterIdentityKind printer_identity_from_model_text(const std::string &text);

const char *printer_identity_model_id(PrinterIdentityKind identity);

bool printer_identity_is_definite(PrinterIdentityKind identity);

void printer_identity_note_object(const std::string &object_name, PrinterIdentityInput &input);

PrinterIdentityKind resolve_printer_identity(const PrinterIdentityInput &input);

PrinterAddDecision printer_add_decision(const PrinterIdentityInput &input);

// Unknown leaves the saved type unchanged. A definite identity replaces it.
std::string registered_printer_type_after(const std::string &saved_type, PrinterIdentityKind resolved);

bool registered_printer_type_changed(const std::string &saved_type, PrinterIdentityKind resolved);

} // namespace Slic3r
