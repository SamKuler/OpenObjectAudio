// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/joc_reconstruction.hpp>

namespace ooa::detail {

// The band-zero coefficients fit the OOA QMF impulse
// bases to exp(-i theta), theta = pi/2 * sin(pi/2 * min(f/75.28 Hz, 1)).
// The transition frequency comes from ICLForge's known-stem 7.1.4 fixture.
// tools/design_joc_phase.py --rate reproduces the symmetric 21-slot fit.
// The SHA-256 of the original 48 kHz coefficients is
// 5f2d7c076ff7dc0454830bb863353b4b189734cbb4e9861649428b1b0e24f96d.
class JocPhase {
public:
    static constexpr std::size_t center = 10;

    using Taps = std::array<std::complex<double>, center + 1>;

    static constexpr const Taps* coefficients(std::uint32_t rate) noexcept {
        switch (rate) {
        case 48000: return &hz48000;
        case 44100: return &hz44100;
        case 32000: return &hz32000;
        case 24000: return &hz24000;
        case 22050: return &hz22050;
        case 16000: return &hz16000;
        default: return nullptr;
        }
    }

    JocPhase(std::size_t channels, const Taps& taps) : delayed_(channels), taps_(&taps) {}

    // At physical hop t all columns are centered on k=t-10, before M[t].
    // Value-initialized delay lines supply zero analysis before the epoch.
    void process(std::span<JocQmfSlot> channels) noexcept {
        for (std::size_t ch = 0; ch < channels.size(); ++ch) {
            auto& slot = channels[ch];
            const auto current_low = slot[0];
            slot.swap(delayed_[ch][slot_index_]);
            if (ch == 3 || ch == 4) { // Table 47 Ls, Rs.
                auto& history = surround_low_[ch - 3];
                history[low_index_] = current_low;
                const auto sample = [&](std::size_t age) {
                    return history[(low_index_ + history.size() - age) % history.size()];
                };
                slot[0] = (*taps_)[0] * sample(center);
                for (std::size_t d = 1; d <= center; ++d)
                    slot[0] += (*taps_)[d] * (sample(center - d) + sample(center + d));
                for (auto& band : std::span(slot).subspan(1))
                    band = {band.imag(), -band.real()};
            }
        }
        slot_index_ = (slot_index_ + 1) % center;
        low_index_ = (low_index_ + 1) % surround_low_[0].size();
    }

private:
    using Complex = std::complex<double>;
    static constexpr Taps hz48000{{
        {0.09475029361238192, -1.196151944176414},
        {0.09247481049233799, -0.1835491307736825},
        {0.08592314165631697, -0.1511781304107111},
        {0.07585015879219176, -0.1113050445337119},
        {0.06339763500016789, -0.07506083412109764},
        {0.04986622133393463, -0.04756099289720962},
        {0.03659077615324227, -0.02875094847435663},
        {0.02462915332158655, -0.01645923760506803},
        {0.01484218843870894, -0.008773879655268872},
        {0.007468491148489557, -0.004102009831742002},
        {0.00271025295612905, -0.001625664210271}
    }};
    static constexpr Taps hz44100{{
        {0.1031275380601742, -1.179048786831663},
        {0.1002033808652078, -0.1668106385415391},
        {0.09182762298573226, -0.1354891248930865},
        {0.07916189071046771, -0.09724741155079752},
        {0.06384581835870132, -0.06304040944626201},
        {0.04778471516067694, -0.03780597711287043},
        {0.03266073957520643, -0.02126198375400638},
        {0.01992133315840794, -0.01111166874356115},
        {0.01016788723799896, -0.00522681862904833},
        {0.003820504597492975, -0.002060115979087525},
        {0.0001797382937974483, -0.0005819528815256476}
    }};
    static constexpr Taps hz32000{{
        {0.1421346866427537, -1.112179716864082},
        {0.1345526525586923, -0.1021037307458898},
        {0.1137884669753054, -0.07690279082038291},
        {0.0850294646308839, -0.04773556884310011},
        {0.05488898941452792, -0.02415589554063895},
        {0.0291515364821434, -0.00963125929698746},
        {0.01127245488433098, -0.002640116044949607},
        {0.001628584582463835, -9.704961456657943e-05},
        {-0.001498116122575582, 0.0004143887730058348},
        {-0.001211141845519736, 0.0002638824911681373},
        {0.0001845304424547707, 4.886424971647641e-05}
    }};
    static constexpr Taps hz24000{{
        {0.1895021933043695, -1.050457575386206},
        {0.1718488662274185, -0.04417412866548878},
        {0.1267924769438245, -0.02917527164951248},
        {0.07317282134005114, -0.01362134346416423},
        {0.02964300685033513, -0.003525689452334979},
        {0.005346112177327758, 0.000361827752016416},
        {-0.002058398144471246, 0.0006912725332339734},
        {-0.0009762882939830066, 0.0001336843218754502},
        {0.0009561543288437819, -0.0001475040753932233},
        {0.001037722214291603, -0.0001161928421949259},
        {-7.306195050479787e-05, -1.182793715690622e-05}
    }};
    static constexpr Taps hz22050{{
        {0.2062640283875763, -1.031685872513769},
        {0.1836672186537684, -0.02709025731971405},
        {0.1277083363978208, -0.01642534387818923},
        {0.06536146100132025, -0.006102101673937928},
        {0.02041628600163617, -0.0003639592121290183},
        {0.000479086341840206, 0.0009652760237179572},
        {-0.002150075646415845, 0.0004095865096769512},
        {0.0004655767247698968, -0.000104062672027274},
        {0.001275193623566514, -0.0001428892900043169},
        {0.0002211171970272764, -1.832040663616099e-05},
        {-0.0006404303316554713, 3.975343230864608e-05}
    }};
    static constexpr Taps hz16000{{
        {0.2842594730438675, -0.9571292306121016},
        {0.2275640881438903, 0.03680942632416691},
        {0.1097556376319892, 0.02271437232884778},
        {0.02251048572526509, 0.009014922771654258},
        {-0.003070351231280494, 0.001298493994513653},
        {0.0002702753506191787, -0.0007160235950687383},
        {0.00150348525208963, -0.0003459444151129757},
        {-0.000622246201120999, 3.206719115868571e-05},
        {-0.0003823991629018654, 2.801554242334349e-05},
        {0.0004825412054193724, -1.829972112375967e-05},
        {-5.423455277237104e-05, -1.262272653066608e-07}
    }};
    std::vector<std::array<JocQmfSlot, center>> delayed_;
    const Taps* taps_;
    std::array<std::array<Complex, 2 * center + 1>, 2> surround_low_{};
    std::size_t slot_index_{}, low_index_{};
};

} // namespace ooa::detail
