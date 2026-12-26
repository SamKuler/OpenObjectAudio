// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/adm_reader.hpp"
#include "timeline.hpp"
#include "matrix_pcm.hpp"

#include <memory>
#include <vector>

namespace ooa::adm_detail {

// Shared by the file and serial ADM readers.
AdmErrorKind public_kind(XmlErrorKind kind);
AdmErrorKind public_kind(BindingErrorKind kind);
void validate_object_controls(AdmObjectControls& controls);
void validate_matrix_variables(const std::optional<AdmMatrixVariables>& variables);
std::vector<AdmProgrammeInfo> programme_infos(const ParsedDocument& document);
std::shared_ptr<AdmMetadata> make_metadata(const CompiledTimeline& timeline, bool report_chna_rows = true);

} // namespace ooa::adm_detail
