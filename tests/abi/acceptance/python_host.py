# SPDX-License-Identifier: Apache-2.0
"""Load one libooa through one installed Python wrapper and print what it reports.

tools/abi_acceptance.py runs this with each SDK's wrapper on each library,
under `python -I`, so only the wrapper directory given here is importable.
"""

import json
import sys


def main() -> int:
    wrapper, library, *queries = sys.argv[1:]
    sys.path.insert(0, wrapper)
    import ooa

    out = {"wrapper": getattr(ooa, "__file__", None), "features": list(getattr(ooa, "FEATURES", []))}
    try:
        lib = ooa.Library(library)
        # The first ABI 1.8 wrappers exposed only the boolean capabilities() view.
        out["tri_state"] = hasattr(lib, "feature_support")
        support = ({name: lib.feature_support(name) for name in out["features"]}
                   if out["tri_state"] else lib.capabilities())
        if queries:
            report = lib.capability_report()
            if "joc_phase_rates" in queries:
                rates = report["joc_phase_rates"]
                report["joc_phase_rates"] = rates[-3:] == [32000, 44100, 48000]
                report["joc_phase_half_rates"] = rates[:3] == [16000, 22050, 24000]
            if "truehd_binaural_96k" in queries:
                report["truehd_binaural_96k"] = 96000 in report["truehd_binaural_input_rates"]
            out["flag_queries"] = {name: report[name] for name in queries}
    except Exception as error:  # noqa: BLE001 - the tool reports any refusal as a failed cell
        out["error"] = f"{type(error).__name__}: {error}"
        print(json.dumps(out))
        return 0
    out["abi"] = list(lib.abi)
    out["version"] = lib.version
    out["support"] = support
    print(json.dumps(out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
