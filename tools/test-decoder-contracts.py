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
        and "if(tier==0&&isQualcomm&&!s_compatPlain){"
        in code
        and 'AMediaFormat_setInt32(fmt,"vendor.rtc-ext-dec-low-latency.enable",1);' in code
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
        ("tier0:qcom-omx-vendor-ll", source.replace("if (tier == 0 && isQualcomm && !s_compatPlain)",
                                                    "if (tier == 0 && isQualcomm && !isLegacyOmx && !s_compatPlain)", 1)),
        ("tier0:qcom-rtc-ll", source.replace('AMediaFormat_setInt32(fmt, "vendor.rtc-ext-dec-low-latency.enable", 1);',
                                             "", 1)),
    ]
    for label, mutated in tier0_mutations:
        if mutated == source or accepts_tier0_qti_sw_exynos(mutated):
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

