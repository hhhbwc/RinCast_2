from pathlib import Path
import re
import sys

REPO = Path(__file__).resolve().parent.parent
SOURCE = REPO / "headset/app/src/main/cpp/media/video_decoder.cpp"
LOGIC_SOURCE = REPO / "headset/app/src/main/cpp/media/decoder_chain_logic.h"
COMMON_SOURCE = REPO / "headset/app/src/main/cpp/media/video_decoder_common.cpp"
AUDIO_SOURCE = REPO / "headset/app/src/main/cpp/media/audio.cpp"
MAIN_ACTIVITY = REPO / "headset/app/src/main/java/app/rincast/vr/MainActivity.java"
NET_SEC_CFG = REPO / "headset/app/src/main/res/xml/network_security_config.xml"

# A retired AImage's GLsync must still be deleted when the image is reclaimed. Two spellings are
# accepted on purpose: the bare one, and the EGL-context-guarded one (glDeleteSync without a
# current context is undefined, and VideoDecoder::Shutdown can run on a thread that never made
# this context current - the guard skips the call there instead of corrupting GL state).
# Dropping the delete entirely is what the check and its mutation must keep catching.
RETIRE_SYNC_DELETE_FORMS = (
    "if (fence) glDeleteSync(fence);",
    "if (fence && eglGetCurrentContext() != EGL_NO_CONTEXT) glDeleteSync(fence);",
)
# Same shape for the shutdown drain: glFinish before the last ReleaseImage, with or without the
# current-context guard.
SHUTDOWN_GLFINISH_FORMS = (
    "if (m_image || !m_retired.empty()) glFinish();",
    "if (hasGlContext && (m_image || !m_retired.empty())) glFinish();",
)


def squash(text: str) -> str:
    return re.sub(r"\s+", "", text)


def first_present(source: str, forms) -> str:
    for form in forms:
        if form in source:
            return form
    return ""


def any_form(code: str, forms) -> bool:
    return any(squash(form) in code for form in forms)


def compact(source: str) -> str:
    stripped = re.sub(r"//[^\n]*|/\*[\s\S]*?\*/", "", source)
    return re.sub(r"\s+", "", stripped)


def extract_function(source: str, signature: str) -> str:
    idx = source.find(signature)
    if idx < 0:
        return ""
    open_brace = source.find("{", idx)
    if open_brace < 0:
        return ""
    depth = 0
    for i in range(open_brace, len(source)):
        ch = source[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[idx:i + 1]
    return ""


def extract_block(source: str, marker: str) -> str:
    """Brace-match the block that follows `marker`; returns the body (without the outer braces)."""
    idx = source.find(marker)
    if idx < 0:
        return ""
    open_brace = source.find("{", idx)
    if open_brace < 0:
        return ""
    depth = 0
    for i in range(open_brace, len(source)):
        ch = source[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[open_brace + 1:i]
    return ""


def accepts_crop(source: str) -> bool:
    code = compact(source)
    return (
        "if(cropStatus!=AMEDIA_OK||"
        "!IsValidDecodedCrop(desc.width,desc.height,crop.left,crop.top,crop.right,crop.bottom))"
    ) in code


def accepts_retire_fence(source: str) -> bool:
    code = compact(source)
    return (
        "GLsyncfence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);" in code
        and "m_retired.push_back({m_image,m_eglImage,fence});" in code
        and "glClientWaitSync(front.fence,GL_SYNC_FLUSH_COMMANDS_BIT," in code
        and "DecideImageRetireAction(" in code
        and "ImageRetireWaitNs(" in code
        and "error-correction.conceal" not in code
        and any_form(code, RETIRE_SYNC_DELETE_FORMS)
    )


def accepts_retire_lifecycle_hardening(source: str, logic_source: str) -> bool:
    logic_fn = compact(extract_function(logic_source, "inline RetireAction DecideImageRetireAction("))
    latch_fn = compact(extract_function(source, "bool VideoDecoder::Latch("))
    shutdown_fn = compact(extract_function(source, "void VideoDecoder::Shutdown("))
    pre_drain_pos = latch_fn.find("drainRetired(true);")
    acquire_pos = latch_fn.find("AImageReader_acquireLatestImage(m_reader,&image)")
    retire_push_pos = latch_fn.find("m_retired.push_back({m_image,m_eglImage,fence});")
    post_drain_pos = latch_fn.find("drainRetired(false);")
    finish_pos = -1
    for form in SHUTDOWN_GLFINISH_FORMS:
        finish_pos = shutdown_fn.find(squash(form))
        if finish_pos >= 0:
            break
    release_pos = shutdown_fn.find("ReleaseImage(m_image,m_eglImage);")
    return (
        "if(!hasFence){returnretiredCount>=reclaimLimit?RetireAction::FinishAndRelease:RetireAction::WaitRetryLater;}"
        in logic_fn
        and "GL_WAIT_FAILED" not in latch_fn
        and pre_drain_pos >= 0
        and acquire_pos > pre_drain_pos
        and retire_push_pos > acquire_pos
        and post_drain_pos > retire_push_pos
        and finish_pos >= 0
        and release_pos > finish_pos
    )


def accepts_recovery_chain_guard(common_source: str, dec_source: str) -> bool:
    c_code = compact(common_source)
    d_code = compact(dec_source)
    return (
        "m_chain.OnQueueEviction()" in c_code
        and "m_chain.OnQueueEviction()" in d_code
        and "m_chain.OnCodecQueued(" in d_code
        and "MAX_INPUT_SIZE" in d_code
    )


def accepts_per_codec_caps_and_https(main_act: str, net_xml: str) -> bool:
    return (
        "hevcMaxW" in main_act
        and "setInstanceFollowRedirects(false)" in main_act
        and 'cleartextTrafficPermitted="false"' in net_xml
        and "rincast.com" in net_xml
    )


def accepts_configure_fail_cleanup(source: str) -> bool:
    input_loop = extract_function(source, "void VideoDecoder::InputLoop()")
    cfg_fail = compact(extract_function(input_loop, "if (!Configure(p.data))"))
    if not cfg_fail:
        # Fallback for already-compacted mutation strings.
        code = compact(source)
        cfg_fail = extract_function(code, "if(!Configure(p.data))")
    return (
        "m_queue.clear();" in cfg_fail
        and "m_chain.OnQueueEviction();" in cfg_fail
        and "m_needKeyframe=true;" in cfg_fail
    )


# The four Qualcomm Codec2 extension keys that may live in the Tier-0 Qualcomm block.
# vendor.rtc-ext-dec-low-latency.enable is an Exynos H.264 key (per Moonlight MediaCodecHelper.java),
# NOT a Qualcomm XR2 key: it must never appear in this block or anywhere in the decoder source.
QTI_VENDOR_KEYS = (
    "vendor.qti-ext-dec-low-latency.enable",
    "vendor.qti-ext-dec-picture-order.enable",
    "vendor.qti-ext-dec-info-misr.disable",
    "vendor.qti-ext-dec-instant-decode.enable",
)
RTC_EXT_KEY = "vendor.rtc-ext-dec-low-latency.enable"
QTI_VENDOR_GATE = "if (tier == 0 && isQualcomm && !isLegacyOmx && !s_compatPlain)"


def _segment_after(block: str, marker: str) -> str:
    idx = block.find(marker)
    return block[idx:] if idx >= 0 else ""


def accepts_tier0_qti_sw_exynos(source: str) -> bool:
    code = compact(source)
    return (
        'constchar*QtiLowLatencyDecoderName(rc::VideoCodecc)' in code
        and '"c2.qti.avc.decoder.low_latency"' in code
        and '"c2.qti.hevc.decoder.low_latency"' in code
        and '"c2.qti.av1.decoder.low_latency"' in code
        and "if(tier==0&&!s_compatPlain){if(constchar*qtiLowLat=QtiLowLatencyDecoderName(m_codec)){m_codecHandle=AMediaCodec_createCodecByName(qtiLowLat);}}" in code
        and "constboolisSoftware=IsSoftwareDecoderName(compName.c_str());" in code
        and "if(!isLegacyOmx&&!isRockchip&&!isSoftware)" in code
        and 'compLower.find("exynos")' in code
        and "constfloatopRateMul=(tier==0&&!isMediatek&&!isExynos)?2.0f:1.0f;" in code
        and "constint32_topRate=(tier==0&&isQualcomm)?std::max<int32_t>(240,int32_t(m_fps*opRateMul+0.5f)):int32_t(m_fps*opRateMul+0.5f);" in code
        and "elseif(isLegacyOmx&&isQualcomm){constint32_topRate=(tier==0)?std::max<int32_t>(240,int32_t(m_fps*2.0f+0.5f)):int32_t(m_fps+0.5f);" in code
        and "if(tier==0&&isQualcomm&&!isLegacyOmx&&!s_compatPlain){"
        in code
        and RTC_EXT_KEY not in code
    )


def accepts_tier0_vendor_peel(source: str) -> bool:
    code = compact(source)
    block = compact(extract_block(source, QTI_VENDOR_GATE))
    if not block:
        return False
    # Every QTI vendor key must be owned by this Qualcomm block (present in it, and nowhere else
    # outside it).
    for key in QTI_VENDOR_KEYS:
        if f'"{key}"' not in block:
            return False
        if code.count(f'"{key}"') != block.count(f'"{key}"'):
            return False
    # The Exynos rtc-ext key is forbidden inside the Qualcomm block and in the source overall.
    if RTC_EXT_KEY in block or RTC_EXT_KEY in code:
        return False
    # Moonlight tryNumber-style peel: peel 0 keeps all keys, peel 1 drops the misc pair, peel 2 keeps
    # only picture-order, peel 3 sends no vendor key.
    if '"vendor.qti-ext-dec-picture-order.enable",1' not in _segment_after(block, "if(peel<=2)"):
        return False
    if '"vendor.qti-ext-dec-low-latency.enable",1' not in _segment_after(block, "if(peel<=1)"):
        return False
    misc_seg = _segment_after(block, "if(peel==0)")
    if '"vendor.qti-ext-dec-info-misr.disable",1' not in misc_seg:
        return False
    if '"vendor.qti-ext-dec-instant-decode.enable",1' not in misc_seg:
        return False
    # The peel retry itself must live outside the key block: 4 Tier-0 peel attempts, then Tier 1/2.
    return (
        "const int peelCount = (tier == 0) ? 4 : 1;" in source
        and "for (int peel = 0; peel < peelCount && !ok; ++peel)" in source
        and "ok = tryConfigure(tier, peel);" in source
        and "auto tryConfigure = [&](int tier, int peel) -> bool {" in source
    )


def accepts_rewound_stats_reset(source: str) -> bool:
    input_loop = compact(extract_function(source, "void VideoDecoder::InputLoop()"))
    if not input_loop:
        return False
    seg = _segment_after(input_loop, "if(frameIndexRewound)")
    return (
        "m_inputTimes.clear();" in seg
        and "m_decodeMsSum=0;" in seg
        and "m_decodeCount=0;" in seg
        and "m_exclDecodeMsSum=0;" in seg
        and "m_exclDecodeCount=0;" in seg
    )


def accepts_texture_unified(source: str) -> bool:
    latch = compact(extract_function(source, "bool VideoDecoder::Latch("))
    if not latch:
        return False
    return (
        "glBindTexture(GL_TEXTURE_EXTERNAL_OES,Texture());" in latch
        and "PublishTextureGeometry(Texture(),int(desc.width),int(desc.height),nextCrop);" in latch
        and "m_texture" not in latch
    )


def accepts_tier_fallback_log(source: str) -> bool:
    code = compact(source)
    # The Tier-to-Tier fallback diagnostic string is pinned by the headset diagnostic logging
    # contract (test-diagnostic-logging-contracts.py); the Tier-0 peel retry keeps its own log between
    # attempts, but the whole-tier fallback must still print the original format.
    return (
        "Tier%dfailed,fallingbacktoTier%d" in code
        and "Tier%dpeel%dfailed,tryingnextattempt" in code
    )


def accepts_audio_callbacks_and_null_guard(audio_source: str) -> bool:
    err_cb = compact(extract_function(audio_source, "void AudioPlayer::ErrorCallback("))
    push_pkt = compact(extract_function(audio_source, "void AudioPlayer::PushPacket("))
    return (
        "error!=AAUDIO_OK&&self&&self->m_enabled" in err_cb
        and "AAUDIO_ERROR_DISCONNECTED" in err_cb
        and "self->m_restart=true" in err_cb
        and "if(!data||size<sizeof(rc::AudioPacketHeader))return;" in push_pkt
    )


def accepts_main_activity_codec_filtering(main_act: str) -> bool:
    code = compact(main_act)
    return (
        "info.isSoftwareOnly()||info.isAlias()" in code
        and 'name.startsWith("c2.vda.")' in code
        and 'name.startsWith("omx.ittiam.")' in code
        and 'name.contains(".sw.")' in code
        and 'name.endsWith("_sw")' in code
        and "vc.getSupportedHeightsFor(width).getUpper()" in code
    )


def main() -> int:
    source = SOURCE.read_text(encoding="utf-8")
    logic_source = LOGIC_SOURCE.read_text(encoding="utf-8")
    common_source = COMMON_SOURCE.read_text(encoding="utf-8")
    audio_source = AUDIO_SOURCE.read_text(encoding="utf-8")
    main_act = MAIN_ACTIVITY.read_text(encoding="utf-8")
    net_xml = NET_SEC_CFG.read_text(encoding="utf-8")

    if not accepts_crop(source):
        print("FAIL: decoded image crop does not enforce the shared bounds validator")
        return 1
    if not accepts_retire_fence(source):
        print("FAIL: VideoDecoder::Latch does not guard retired AImage reclamation with GLsync/DecideImageRetireAction")
        return 1
    if not accepts_retire_lifecycle_hardening(source, logic_source):
        print("FAIL: VideoDecoder retire lifecycle missing no-fence FinishAndRelease, GL_WAIT_FAILED guard, pre-acquire drain, or Shutdown glFinish")
        return 1
    if not accepts_recovery_chain_guard(common_source, source):
        print("FAIL: decoder chain does not isolate evicted frames from stale kVideoRecovery or configure MAX_INPUT_SIZE")
        return 1
    if not accepts_per_codec_caps_and_https(main_act, net_xml):
        print("FAIL: MainActivity / network_security_config missing per-codec caps or HTTPS hardening")
        return 1
    if not accepts_configure_fail_cleanup(source):
        print("FAIL: VideoDecoder::InputLoop missing queue clear, OnQueueEviction, or m_needKeyframe on Configure(p.data) failure")
        return 1
    if not accepts_tier0_qti_sw_exynos(source):
        print("FAIL: VideoDecoder Tier-0 missing QtiLowLatencyDecoderName, IsSoftwareDecoderName, or Exynos 2.0f operating-rate guard")
        return 1
    if not accepts_tier0_vendor_peel(source):
        print("FAIL: VideoDecoder Tier-0 vendor-key peel missing QTI key/block ownership, rtc-ext ban, peel gates, or retry loop")
        return 1
    if not accepts_rewound_stats_reset(source):
        print("FAIL: VideoDecoder InputLoop does not reset decode-time sums/counts on frame-index rewind")
        return 1
    if not accepts_texture_unified(source):
        print("FAIL: VideoDecoder Latch does not bind/publish through Texture() uniformly")
        return 1
    if not accepts_tier_fallback_log(source):
        print("FAIL: VideoDecoder missing Tier fallback diagnostic string or Tier-0 peel retry log")
        return 1
    if not accepts_audio_callbacks_and_null_guard(audio_source):
        print("FAIL: AudioPlayer missing self && self->m_enabled ErrorCallback guard or !data PushPacket guard")
        return 1
    if not accepts_main_activity_codec_filtering(main_act):
        print("FAIL: MainActivity missing isAlias skip, .sw./_sw/c2.vda./omx.ittiam. filter, or getSupportedHeightsFor(width)")
        return 1

    code = compact(source)
    old = "!IsValidDecodedCrop(desc.width,desc.height,crop.left,crop.top,crop.right,crop.bottom)"
    crop_mutations = [
        code.replace(old, "crop.right<=crop.left||crop.bottom<=crop.top", 1),
        code.replace(old, "crop.left>=0&&crop.top>=0", 1),
        code.replace(old, "true", 1),
        code.replace(old, "", 1),
    ]
    for index, mutated in enumerate(crop_mutations, 1):
        if mutated == code or accepts_crop(mutated):
            print(f"FAIL: decoded-crop mutation {index} was not rejected")
            return 1

    fence_mutations = [
        code.replace("GLsyncfence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);", "", 1),
        code.replace("glClientWaitSync(front.fence,GL_SYNC_FLUSH_COMMANDS_BIT,", "glClientWaitSync(front.fence,0,", 1),
        code.replace("DecideImageRetireAction(", "LegacyRetire(", 1),
        code.replace(squash(first_present(source, RETIRE_SYNC_DELETE_FORMS)), "", 1),
    ]
    for index, mutated in enumerate(fence_mutations, 1):
        if mutated == code or accepts_retire_fence(mutated):
            print(f"FAIL: retire-fence mutation {index} was not rejected")
            return 1

    lifecycle_mutations = [
        ("lifecycle:no-fence-release-now",
         source,
         logic_source.replace(
             "return retiredCount >= reclaimLimit ? RetireAction::FinishAndRelease : RetireAction::WaitRetryLater;",
             "return retiredCount >= reclaimLimit ? RetireAction::ReleaseNow : RetireAction::WaitRetryLater;", 1)),
        ("lifecycle:wait-failed-signaled",
         source.replace(
             "fenceSignaled = (wait == GL_ALREADY_SIGNALED || wait == GL_CONDITION_SATISFIED);",
             "fenceSignaled = (wait == GL_ALREADY_SIGNALED || wait == GL_CONDITION_SATISFIED || wait == GL_WAIT_FAILED);", 1),
         logic_source),
        ("lifecycle:drop-pre-acquire-drain",
         source.replace("drainRetired(true);", "", 1),
         logic_source),
        ("lifecycle:drop-shutdown-glfinish",
         source.replace(first_present(source, SHUTDOWN_GLFINISH_FORMS), "", 1),
         logic_source),
    ]
    for label, mut_src, mut_logic in lifecycle_mutations:
        if (mut_src == source and mut_logic == logic_source) or accepts_retire_lifecycle_hardening(mut_src, mut_logic):
            print(f"FAIL: {label} mutation was not rejected")
            return 1

    c_code = compact(common_source)
    if accepts_recovery_chain_guard(c_code.replace("m_chain.OnQueueEviction()", "noop()"), source):
        print("FAIL: queue eviction chain-reset mutation was not rejected")
        return 1
    if accepts_recovery_chain_guard(common_source, code.replace("m_chain.OnCodecQueued(", "noop(")):
        print("FAIL: codec-queued watermark mutation was not rejected")
        return 1

    cfg_fail_mutations = [
        ("configure-fail:queue-clear", source.replace("m_queue.clear();\n                m_chain.OnQueueEviction();",
                                                      "m_chain.OnQueueEviction();", 1)),
        ("configure-fail:eviction", source.replace("m_chain.OnQueueEviction();\n                m_needKeyframe = true;",
                                                   "m_needKeyframe = true;", 1)),
        ("configure-fail:need-keyframe", source.replace("m_needKeyframe = true;\n                continue;",
                                                        "continue;", 1)),
    ]
    for label, mutated in cfg_fail_mutations:
        if mutated == source or accepts_configure_fail_cleanup(mutated):
            print(f"FAIL: {label} mutation was not rejected")
            return 1

    tier0_mutations = [
        ("tier0:qti-name", source.replace("QtiLowLatencyDecoderName(m_codec)", "nullptr", 1)),
        ("tier0:qti-hevc", source.replace("c2.qti.hevc.decoder.low_latency", "c2.qti.hevc.decoder", 1)),
        ("tier0:is-software", source.replace("IsSoftwareDecoderName(compName.c_str())", "false", 1)),
        ("tier0:exynos-oprate", source.replace("(tier == 0 && !isMediatek && !isExynos) ? 2.0f : 1.0f",
                                               "(tier == 0 && !isMediatek) ? 2.0f : 1.0f", 1)),
        ("tier0:qcom-c2-oprate-floor", source.replace("std::max<int32_t>(240, int32_t(m_fps * opRateMul + 0.5f))",
                                                      "int32_t(m_fps * opRateMul + 0.5f)", 1)),
        ("tier0:qcom-omx-oprate", source.replace("std::max<int32_t>(240, int32_t(m_fps * 2.0f + 0.5f))",
                                                 "int32_t(m_fps + 0.5f)", 1)),
        ("tier0:qcom-omx-vendor-ll-ungated", source.replace("if (tier == 0 && isQualcomm && !isLegacyOmx && !s_compatPlain)",
                                                    "if (tier == 0 && isQualcomm && !s_compatPlain)", 1)),
        ("tier0:qcom-omx-vendor-ll-inverted", source.replace("if (tier == 0 && isQualcomm && !isLegacyOmx && !s_compatPlain)",
                                                    "if (tier == 0 && isQualcomm && isLegacyOmx && !s_compatPlain)", 1)),
    ]
    for label, mutated in tier0_mutations:
        if mutated == source or accepts_tier0_qti_sw_exynos(mutated):
            print(f"FAIL: {label} mutation was not rejected")
            return 1

    peel_inject = (
        QTI_VENDOR_GATE + " {\n"
        + "                AMediaFormat_setInt32(fmt, \"" + RTC_EXT_KEY + "\", 1);"
    )
    peel_mutations = [
        ("peel:rtc-ext-injected", source.replace(QTI_VENDOR_GATE + " {", peel_inject, 1)),
        ("peel:qti-ll-drop", source.replace('AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-low-latency.enable", 1);',
                                            "", 1)),
        ("peel:picture-order-gate", source.replace("if (peel <= 2)", "if (peel <= 1)", 1)),
        ("peel:qti-ll-gate", source.replace("if (peel <= 1)", "if (peel == 0)", 1)),
        ("peel:misc-info-misr-drop", source.replace(
            'AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-info-misr.disable", 1);', "", 1)),
        ("peel:misc-instant-drop", source.replace(
            'AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-instant-decode.enable", 1);', "", 1)),
        ("peel:peel-count-one", source.replace("const int peelCount = (tier == 0) ? 4 : 1;",
                                               "const int peelCount = 1;", 1)),
        ("peel:flatten-attempt", source.replace("ok = tryConfigure(tier, peel);",
                                                "ok = tryConfigure(tier, 0);", 1)),
    ]
    for label, mutated in peel_mutations:
        if mutated == source or accepts_tier0_vendor_peel(mutated):
            print(f"FAIL: {label} mutation was not rejected")
            return 1

    rewound_tuple = (
        "m_decodeMsSum = 0;\n                m_decodeCount = 0;\n"
        "                m_exclDecodeMsSum = 0;\n                m_exclDecodeCount = 0;"
    )
    rewound_mutations = [
        ("rewound:decode-sum-drop", source.replace(
            rewound_tuple,
            "m_decodeCount = 0;\n                m_exclDecodeMsSum = 0;\n                m_exclDecodeCount = 0;", 1)),
        ("rewound:count-drop", source.replace(
            rewound_tuple,
            "m_decodeMsSum = 0;\n                m_exclDecodeMsSum = 0;\n                m_exclDecodeCount = 0;", 1)),
        ("rewound:excl-sum-drop", source.replace(
            rewound_tuple,
            "m_decodeMsSum = 0;\n                m_decodeCount = 0;\n                m_exclDecodeCount = 0;", 1)),
        ("rewound:excl-count-drop", source.replace(
            rewound_tuple,
            "m_decodeMsSum = 0;\n                m_decodeCount = 0;\n                m_exclDecodeMsSum = 0;", 1)),
        ("rewound:condition-drop", source.replace("if (frameIndexRewound)", "if (false)", 1)),
    ]
    for label, mutated in rewound_mutations:
        if mutated == source or accepts_rewound_stats_reset(mutated):
            print(f"FAIL: {label} mutation was not rejected")
            return 1

    texture_mutations = [
        ("texture:bind-member", source.replace("glBindTexture(GL_TEXTURE_EXTERNAL_OES, Texture());",
                                               "glBindTexture(GL_TEXTURE_EXTERNAL_OES, m_texture);", 1)),
        ("texture:publish-member", source.replace("PublishTextureGeometry(Texture(),",
                                                  "PublishTextureGeometry(m_texture,", 1)),
    ]
    for label, mutated in texture_mutations:
        if mutated == source or accepts_texture_unified(mutated):
            print(f"FAIL: {label} mutation was not rejected")
            return 1

    fallback_statement = (
        'RC_LOGW("Decoder %s %dx%d: Tier %d failed, falling back to Tier %d", Mime(m_codec), m_width, '
        "m_height,\n                    tier, tier + 1);"
    )
    peel_statement = (
        'RC_LOGW("Decoder %s %dx%d: Tier %d peel %d failed, trying next attempt", Mime(m_codec), m_width,\n'
        "                        m_height, tier, peel);"
    )
    fallback_log_mutations = [
        ("fallback-log:tier-drop", source.replace(fallback_statement, "", 1)),
        ("fallback-log:peel-drop", source.replace(peel_statement, "", 1)),
    ]
    for label, mutated in fallback_log_mutations:
        if mutated == source or accepts_tier_fallback_log(mutated):
            print(f"FAIL: {label} mutation was not rejected")
            return 1

    audio_mutations = [
        ("audio:error-enabled", audio_source.replace("self && self->m_enabled", "self", 1)),
        ("audio:push-null", audio_source.replace("if (!data || size < sizeof(rc::AudioPacketHeader)) return;",
                                                 "if (size < sizeof(rc::AudioPacketHeader)) return;", 1)),
    ]
    for label, mutated in audio_mutations:
        if mutated == audio_source or accepts_audio_callbacks_and_null_guard(mutated):
            print(f"FAIL: {label} mutation was not rejected")
            return 1

    main_act_mutations = [
        ("mainact:is-alias", main_act.replace("info.isSoftwareOnly() || info.isAlias()", "info.isSoftwareOnly()", 1)),
        ("mainact:c2-vda", main_act.replace('name.startsWith("c2.vda.") || ', "", 1)),
        ("mainact:omx-ittiam", main_act.replace('name.startsWith("omx.ittiam.") ||', "", 1)),
        ("mainact:sw-filter", main_act.replace('name.contains(".sw.") || name.endsWith("_sw")', "false", 1)),
        ("mainact:heights-for-w", main_act.replace("vc.getSupportedHeightsFor(width).getUpper()",
                                                   "vc.getSupportedHeights().getUpper()", 1)),
    ]
    for label, mutated in main_act_mutations:
        if mutated == main_act or accepts_main_activity_codec_filtering(mutated):
            print(f"FAIL: {label} mutation was not rejected")
            return 1

    total_mutations = (
        len(crop_mutations)
        + len(fence_mutations)
        + len(lifecycle_mutations)
        + 2
        + len(cfg_fail_mutations)
        + len(tier0_mutations)
        + len(peel_mutations)
        + len(rewound_mutations)
        + len(texture_mutations)
        + len(fallback_log_mutations)
        + len(audio_mutations)
        + len(main_act_mutations)
    )
    print(
        "PASS: decoded crop bounds, GLsync retire guard, kVideoRecovery isolation, Configure-fail cleanup, "
        "Tier-0 QTI/SW/Exynos guards, AudioPlayer safety, MainActivity codec filtering & HTTPS contracts enforced; "
        f"{total_mutations} regressions rejected"
    )
    print("Scope: source contract only; MediaCodec, EGL and visual output were not executed")
    return 0


if __name__ == "__main__":
    sys.exit(main())

