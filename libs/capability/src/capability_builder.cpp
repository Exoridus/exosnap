#include <capability/capability_builder.h>
#include <capability/translatable.h>

#include <capability/capability_set.h>
#include <capability/config_types.h>
#include <capability/encoder_format_capability.h>
#include <capability/runtime_snapshot.h>
#include <capability/support_level.h>

#include <string>
#include <utility>

namespace exosnap::capability {

CapabilitySet CapabilityBuilder::BuildStaticValidatedBaseline() {
    CapabilitySet caps;
    caps.gpu_adapter_name = "validated-baseline-static";
    caps.nvenc_dll_present = true;
    caps.mf_webcam_available = true; // S4: baseline assumes MF present

    caps.containers.emplace(Container::Matroska,
                            SupportAnnotation{SupportLevel::Available,
                                              EXOSNAP_TRANSLATABLE("Capabilities", "Primary validated container.")});
    caps.containers.emplace(Container::Mp4,
                            SupportAnnotation{SupportLevel::Available,
                                              EXOSNAP_TRANSLATABLE("Capabilities", "Validated MP4 H.264+AAC path.")});
    caps.containers.emplace(
        Container::WebM, SupportAnnotation{SupportLevel::Available,
                                           EXOSNAP_TRANSLATABLE("Capabilities", "Primary validated WebM container.")});

    caps.video_codecs.emplace(
        VideoCodec::Av1,
        SupportAnnotation{SupportLevel::Available, EXOSNAP_TRANSLATABLE("Capabilities", "Validated NVENC AV1 path.")});
    caps.video_codecs.emplace(VideoCodec::Hevc,
                              SupportAnnotation{SupportLevel::ValidUnvalidated,
                                                "HEVC NVENC + Matroska V_MPEGH/ISO/HEVC implemented in 0.7.0; "
                                                "not yet validated on recording hardware."});
    caps.video_codecs.emplace(VideoCodec::H264,
                              SupportAnnotation{SupportLevel::Available,
                                                EXOSNAP_TRANSLATABLE("Capabilities", "Validated NVENC H.264 path.")});

    caps.audio_codecs.emplace(
        AudioCodec::Opus,
        SupportAnnotation{
            SupportLevel::Available,
            EXOSNAP_TRANSLATABLE("Capabilities", "Opus encoder implemented via libopus (static); M4 Phase 3.")});
    caps.audio_codecs.emplace(
        AudioCodec::Aac,
        SupportAnnotation{SupportLevel::Available,
                          EXOSNAP_TRANSLATABLE(
                              "Capabilities", "AAC-LC via FFmpeg's bundled native encoder (LGPL); always available.")});
    caps.audio_codecs.emplace(
        AudioCodec::Pcm, SupportAnnotation{SupportLevel::Available,
                                           "Uncompressed S16LE PCM (A_PCM/INT/LIT); Matroska-only (0.6.0 Audio v2)."});
    caps.audio_codecs.emplace(
        AudioCodec::Flac,
        SupportAnnotation{SupportLevel::Available,
                          EXOSNAP_TRANSLATABLE("Capabilities",
                                               "Lossless FLAC (A_FLAC) via libFLAC; Matroska-only (0.6.0 Audio v2).")});

    caps.chroma_modes.emplace(
        ChromaSubsampling::Cs420,
        SupportAnnotation{SupportLevel::Available, EXOSNAP_TRANSLATABLE("Capabilities", "Validated chroma mode.")});
    caps.chroma_modes.emplace(ChromaSubsampling::Cs422,
                              SupportAnnotation{SupportLevel::NotImplemented, "4:2:2 path is not implemented."});
    // 4:4:4 is a real 8-bit H.264/HEVC expert path (AYUV input, NVENC High 4:4:4 /
    // HEVC FREXT). This dimension-level annotation only states the path EXISTS
    // (mirroring the 10-bit Bit10 entry); the per-codec truth (H.264/HEVC only,
    // never AV1, never 10-bit) lives in chroma444 + the static matrix.
    caps.chroma_modes.emplace(
        ChromaSubsampling::Cs444,
        SupportAnnotation{SupportLevel::ValidUnvalidated,
                          "4:4:4 (8-bit H.264/HEVC) implemented; not yet validated on recording hardware."});

    // Per-codec 4:4:4 (YUV444, 8-bit) capability. H.264 (High 4:4:4 Predictive) and
    // HEVC (Range Extensions) carry 4:4:4; AV1 NVENC is 4:2:0 Main only. Baseline is
    // ValidUnvalidated for H.264/HEVC (implemented, not hardware-validated) and
    // NotImplemented for AV1; a real per-GPU probe downgrades H.264/HEVC when the
    // specific GPU cannot do it (ApplyNvencYuv444Support).
    caps.chroma444.emplace(
        VideoCodec::H264,
        SupportAnnotation{
            SupportLevel::ValidUnvalidated,
            EXOSNAP_TRANSLATABLE("Capabilities",
                                 "H.264 High 4:4:4 Predictive (8-bit); not yet validated on recording hardware.")});
    caps.chroma444.emplace(
        VideoCodec::Hevc,
        SupportAnnotation{
            SupportLevel::ValidUnvalidated,
            EXOSNAP_TRANSLATABLE("Capabilities",
                                 "HEVC Range Extensions 4:4:4 (8-bit); not yet validated on recording hardware.")});
    caps.chroma444.emplace(VideoCodec::Av1, SupportAnnotation{SupportLevel::NotImplemented,
                                                              "AV1 NVENC is 4:2:0 only; use H.264 or HEVC for 4:4:4."});

    for (VideoCodec codec : AllVideoCodecs()) {
        caps.bframe_capability.emplace(
            codec, BFrameCapability{SupportAnnotation{SupportLevel::NotImplemented,
                                                      "B-frame support not yet probed on this hardware."},
                                    0, 0});
        caps.lookahead.emplace(
            codec, SupportAnnotation{
                       SupportLevel::NotImplemented,
                       EXOSNAP_TRANSLATABLE("Capabilities", "Lookahead support not yet probed on this hardware.")});
        caps.temporal_aq.emplace(
            codec, SupportAnnotation{
                       SupportLevel::NotImplemented,
                       EXOSNAP_TRANSLATABLE("Capabilities", "Temporal-AQ support not yet probed on this hardware.")});
    }

    caps.bit_depths.emplace(
        BitDepth::Bit8,
        SupportAnnotation{SupportLevel::Available, EXOSNAP_TRANSLATABLE("Capabilities", "Validated bit depth.")});
    caps.bit_depths.emplace(
        BitDepth::Bit10,
        SupportAnnotation{SupportLevel::ValidUnvalidated,
                          EXOSNAP_TRANSLATABLE("Capabilities",
                                               "10-bit HEVC/AV1 via NVENC Main10/P010 implemented in 0.7.0 "
                                               "(SDR BT.709); not yet validated on recording hardware. "
                                               "Requires HEVC or AV1; H.264 is 8-bit only.")});

    // Static implementation support only. Every runtime/device view replaces
    // these annotations with the selected codec's P010/profile/10-bit evidence.
    caps.hdr10_native.emplace(
        VideoCodec::Av1,
        SupportAnnotation{SupportLevel::ValidUnvalidated, "AV1 HDR10 requires a successful P010/10-bit device probe."});
    caps.hdr10_native.emplace(VideoCodec::Hevc,
                              SupportAnnotation{SupportLevel::ValidUnvalidated,
                                                "HEVC HDR10 requires a successful P010/Main10 device probe."});
    caps.hdr10_native.emplace(
        VideoCodec::H264,
        SupportAnnotation{
            SupportLevel::NotImplemented,
            EXOSNAP_TRANSLATABLE("Capabilities",
                                 "H.264 has no 10-bit/HDR10 path (8-bit only). Use HEVC or AV1 for HDR10.")});

    caps.resolution_constraint.max_width = 0;
    caps.resolution_constraint.max_height = 0;
    caps.resolution_constraint.must_be_even = true;

    return caps;
}

CapabilitySet CapabilityBuilder::BuildEffectiveCapabilities(const RuntimeCapabilitySnapshot& snapshot) {
    CapabilitySet caps = BuildStaticValidatedBaseline();
    caps.runtime = snapshot;

    // Propagate best-effort metadata from snapshot into legacy fields.
    caps.gpu_adapter_name = snapshot.nvidia.adapter_name;
    caps.nvenc_dll_present = snapshot.nvidia.nvenc_dll_present;
    caps.mf_webcam_available = snapshot.mf_webcam.available; // S4: gate webcam UI

    // --- Downgrade rule A: missing NVENC blocks AV1 path ---
    // NVENC is required when the DLL is not present or API version is not valid.
    if (!snapshot.nvidia.nvenc_dll_present || !snapshot.nvidia.nvenc_api_version_valid) {
        const std::string nvenc_reason = EXOSNAP_TRANSLATABLE(
            "Capabilities", "NVIDIA NVENC is not available on this system. "
                            "Install a supported NVIDIA driver or switch to a non-NVENC recording profile.");

        // Lower the dimension-level annotation for all NVENC codecs.
        caps.video_codecs[VideoCodec::Av1] = SupportAnnotation{SupportLevel::NotImplemented, nvenc_reason};
        caps.video_codecs[VideoCodec::H264] = SupportAnnotation{SupportLevel::NotImplemented, nvenc_reason};
        caps.video_codecs[VideoCodec::Hevc] = SupportAnnotation{SupportLevel::NotImplemented, nvenc_reason};

        // 10-bit requires NVENC (HEVC Main10 / AV1 10-bit). Without NVENC it cannot be
        // produced at all, so downgrade it to NotImplemented mirroring the HEVC codec.
        caps.bit_depths[BitDepth::Bit10] = SupportAnnotation{SupportLevel::NotImplemented, nvenc_reason};
    }

    // AAC has no runtime-availability downgrade rule: it is encoded
    // by FFmpeg's bundled native AAC-LC encoder, which ships with every build and
    // has no external/OS dependency to probe. The static baseline's Available
    // annotation (BuildStaticValidatedBaseline above) always stands.

    // --- HEVC (0.7.0) ---
    // The static baseline sets Hevc to ValidUnvalidated (implemented engine path,
    // not yet validated on recording hardware). Downgrade rule A above lowers it to
    // NotImplemented when NVENC is absent, mirroring AV1/H.264. A live GPU smoke test is
    // required before promoting HEVC to Available.
    // H.264 is Available in the baseline and is handled by downgrade rule A above.

    // --- Per-GPU NVENC codec-GUID refinement (truthful detection) ---
    // Runs AFTER the DLL-presence gate: when NVENC is absent, rule A already set every
    // codec to NotImplemented and nvenc_codec_probed is false, so this is a no-op. When a
    // real session probe ran, it downgrades codecs this specific GPU generation cannot
    // encode (e.g. AV1 on pre-Ada hardware) that the static baseline optimistically
    // advertised.
    ApplyNvencCodecSupport(caps, snapshot.nvidia);
    ApplyNvencYuv444Support(caps, snapshot.nvidia);
    ApplyNvencAdvancedEncodeSupport(caps, snapshot.nvidia);
    ApplyNvencFormatSupport(caps, snapshot.nvidia);

    return caps;
}

void ApplyNvencFormatSupport(CapabilitySet& caps, const NvidiaRuntimeFacts& facts) {
    const auto apply = [&caps, &facts](VideoCodec codec, bool advertised, CodecFormatCapabilities formats) {
        // An adapter session can prove format support without reporting the runtime API version.
        if (!facts.nvenc_dll_present || (!facts.nvenc_api_version_valid && !facts.nvenc_codec_probed)) {
            formats = {EncoderFormatSupport::Unavailable, EncoderFormatSupport::Unavailable,
                       EncoderFormatSupport::Unavailable};
        } else if (!facts.nvenc_codec_probed) {
            const auto unprobed = [](EncoderFormatSupport support) {
                return support == EncoderFormatSupport::Unavailable ? support : EncoderFormatSupport::Unknown;
            };
            formats = {unprobed(formats.nv12), unprobed(formats.p010), unprobed(formats.ayuv)};
        } else if (!advertised) {
            formats = {EncoderFormatSupport::Unsupported, EncoderFormatSupport::Unsupported,
                       EncoderFormatSupport::Unsupported};
        }
        caps.encoder_formats[codec] = formats;
        caps.chroma444[codec] = EncoderFormatAnnotation(
            QueryEncoderFormatSupport(codec, formats, ChromaSubsampling::Cs444, BitDepth::Bit8));
        if (IsSelectable(caps.chroma444[codec]))
            caps.chroma444[codec].level = SupportLevel::ValidUnvalidated;
        if (codec != VideoCodec::H264) {
            auto annotation = EncoderFormatAnnotation(
                QueryEncoderFormatSupport(codec, formats, ChromaSubsampling::Cs420, BitDepth::Bit10));
            if (IsSelectable(annotation)) {
                annotation.level = SupportLevel::ValidUnvalidated;
                annotation.reason = EXOSNAP_TRANSLATABLE(
                    "Capabilities", "P010, 10-bit encoding and the required profile are supported on this adapter; "
                                    "HDR capture and signaling require separate validation.");
            }
            caps.hdr10_native[codec] = std::move(annotation);
        }
    };
    apply(VideoCodec::H264, facts.nvenc_h264, facts.nvenc_formats_h264);
    apply(VideoCodec::Hevc, facts.nvenc_hevc, facts.nvenc_formats_hevc);
    apply(VideoCodec::Av1, facts.nvenc_av1, facts.nvenc_formats_av1);

    auto ten_bit = EncoderFormatSupport::Unsupported;
    for (const auto codec : {VideoCodec::Hevc, VideoCodec::Av1}) {
        const auto support = caps.QueryEncoderFormat(codec, ChromaSubsampling::Cs420, BitDepth::Bit10);
        if (support == EncoderFormatSupport::Supported) {
            ten_bit = support;
            break;
        }
        if (support == EncoderFormatSupport::Unknown || support == EncoderFormatSupport::Unavailable)
            ten_bit = support;
    }
    caps.bit_depths[BitDepth::Bit10] = EncoderFormatAnnotation(ten_bit);
    if (ten_bit == EncoderFormatSupport::Supported)
        caps.bit_depths[BitDepth::Bit10].level = SupportLevel::ValidUnvalidated;
}

void ApplyNvencCodecSupport(CapabilitySet& caps, const NvidiaRuntimeFacts& facts) {
    // Only a real, successful per-GPU probe is authoritative. Without it the static
    // baseline (or the NVENC DLL-presence gate) stands — never regress to "no codecs".
    if (!facts.nvenc_codec_probed) {
        return;
    }

    auto downgrade_if_unsupported = [&caps](VideoCodec codec, bool supported, const std::string& reason) {
        if (supported) {
            return; // GPU encodes this codec — keep the baseline annotation.
        }
        // Preserve a stricter existing annotation (e.g. NotImplemented from the DLL gate)
        // rather than overwriting it; only downgrade when the codec is still selectable.
        const auto it = caps.video_codecs.find(codec);
        if (it == caps.video_codecs.end() || IsSelectable(it->second.level)) {
            caps.video_codecs[codec] = SupportAnnotation{SupportLevel::NotImplemented, reason};
        }
    };

    downgrade_if_unsupported(VideoCodec::Av1, facts.nvenc_av1,
                             EXOSNAP_TRANSLATABLE("Capabilities",
                                                  "This GPU does not support AV1 NVENC encoding "
                                                  "(NVIDIA Ada Lovelace / RTX 40 series or newer is required)."));
    downgrade_if_unsupported(
        VideoCodec::Hevc, facts.nvenc_hevc,
        EXOSNAP_TRANSLATABLE("Capabilities", "This GPU does not support HEVC (H.265) NVENC encoding."));
    downgrade_if_unsupported(VideoCodec::H264, facts.nvenc_h264,
                             EXOSNAP_TRANSLATABLE("Capabilities", "This GPU does not support H.264 NVENC encoding."));
}

void ApplyNvencYuv444Support(CapabilitySet& caps, const NvidiaRuntimeFacts& facts) {
    // Without an authoritative probe, keep the ValidUnvalidated baseline (AV1 stays
    // NotImplemented via the baseline map). Never regress headless CI to "no 4:4:4".
    if (!facts.nvenc_codec_probed) {
        return;
    }

    auto downgrade_if_unsupported = [&caps](VideoCodec codec, bool supported, const std::string& reason) {
        if (supported) {
            return; // GPU encodes 4:4:4 for this codec — keep the baseline annotation.
        }
        const auto it = caps.chroma444.find(codec);
        if (it == caps.chroma444.end() || IsSelectable(it->second.level)) {
            caps.chroma444[codec] = SupportAnnotation{SupportLevel::NotImplemented, reason};
        }
    };

    downgrade_if_unsupported(
        VideoCodec::H264, facts.nvenc_yuv444_h264,
        EXOSNAP_TRANSLATABLE("Capabilities", "This GPU does not support H.264 4:4:4 (YUV444) NVENC encoding."));
    downgrade_if_unsupported(
        VideoCodec::Hevc, facts.nvenc_yuv444_hevc,
        EXOSNAP_TRANSLATABLE("Capabilities", "This GPU does not support HEVC 4:4:4 (YUV444) NVENC encoding."));
    // AV1 is not probed for 4:4:4 — it has no NVENC 4:4:4 path and stays
    // NotImplemented from the baseline.
}

void ApplyNvencAdvancedEncodeSupport(CapabilitySet& caps, const NvidiaRuntimeFacts& facts) {
    if (!facts.nvenc_codec_probed) {
        return; // fail-closed baseline stands — no real probe ran
    }
    auto apply = [&caps](VideoCodec codec, bool advertised, const NvencAdvancedEncodeFacts& adv) {
        if (!advertised) {
            return; // codec not advertised at all -> leave NotImplemented/0 baseline
        }
        caps.bframe_capability[codec] = BFrameCapability{
            SupportAnnotation{
                adv.max_bframes > 0 ? SupportLevel::ValidUnvalidated : SupportLevel::NotImplemented,
                adv.max_bframes > 0
                    ? EXOSNAP_TRANSLATABLE("Capabilities",
                                           "Probed on this GPU/driver; not yet validated by ExoSnap's own encode path.")
                    : "GPU/driver reports 0 max B-frames for this codec."},
            adv.max_bframes, adv.bframe_ref_mode};
        caps.lookahead[codec] = SupportAnnotation{
            adv.lookahead ? SupportLevel::ValidUnvalidated : SupportLevel::NotImplemented,
            adv.lookahead
                ? EXOSNAP_TRANSLATABLE("Capabilities",
                                       "Probed on this GPU/driver; not yet validated by ExoSnap's own encode path.")
                : "GPU/driver does not report lookahead support for this codec."};
        caps.temporal_aq[codec] = SupportAnnotation{
            adv.temporal_aq ? SupportLevel::ValidUnvalidated : SupportLevel::NotImplemented,
            adv.temporal_aq
                ? EXOSNAP_TRANSLATABLE("Capabilities",
                                       "Probed on this GPU/driver; not yet validated by ExoSnap's own encode path.")
                : EXOSNAP_TRANSLATABLE("Capabilities",
                                       "GPU/driver does not report Temporal-AQ support for this codec.")};
    };
    apply(VideoCodec::H264, facts.nvenc_h264, facts.nvenc_adv_h264);
    apply(VideoCodec::Hevc, facts.nvenc_hevc, facts.nvenc_adv_hevc);
    apply(VideoCodec::Av1, facts.nvenc_av1, facts.nvenc_adv_av1);
}

CapabilitySet CapabilityBuilder::BuildFromHardwareQuery() {
    const RuntimeCapabilitySnapshot snapshot = QueryRuntimeFacts();
    CapabilitySet caps = BuildEffectiveCapabilities(snapshot);
    // Only a set that just came from a real, completed hardware probe is
    // authoritative enough to gate a recording-start decision.
    caps.probed = true;
    return caps;
}

} // namespace exosnap::capability
