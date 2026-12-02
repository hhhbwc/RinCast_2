from pathlib import Path
import re
import sys

REPO = Path(__file__).resolve().parent.parent
SOURCE = REPO / "headset/app/src/main/cpp/media/video_decoder.cpp"
COMMON_SOURCE = REPO / "headset/app/src/main/cpp/media/video_decoder_common.cpp"
MAIN_ACTIVITY = REPO / "headset/app/src/main/java/app/rincast/vr/MainActivity.java"
NET_SEC_CFG = REPO / "headset/app/src/main/res/xml/network_security_config.xml"


def compact(source: str) -> str:
    stripped = re.sub(r"//[^\n]*|/\*[\s\S]*?\*/", "", source)
    return re.sub(r"\s+", "", stripped)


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
        and "glClientWaitSync(front.fence,0,0)" in code
        and "DecideImageRetireAction(" in code
        and "ImageRetireWaitNs(" in code
        and "error-correction.conceal" not in code
        and "if(fence)glDeleteSync(fence);" in code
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


def main() -> int:
    source = SOURCE.read_text(encoding="utf-8")
    common_source = COMMON_SOURCE.read_text(encoding="utf-8")
    main_act = MAIN_ACTIVITY.read_text(encoding="utf-8")
    net_xml = NET_SEC_CFG.read_text(encoding="utf-8")
    if not accepts_crop(source):
        print("FAIL: decoded image crop does not enforce the shared bounds validator")
        return 1
    if not accepts_retire_fence(source):
        print("FAIL: VideoDecoder::Latch does not guard retired AImage reclamation with GLsync/DecideImageRetireAction")
        return 1
    if not accepts_recovery_chain_guard(common_source, source):
        print("FAIL: decoder chain does not isolate evicted frames from stale kVideoRecovery or configure MAX_INPUT_SIZE")
        return 1
    if not accepts_per_codec_caps_and_https(main_act, net_xml):
        print("FAIL: MainActivity / network_security_config missing per-codec caps or HTTPS hardening")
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
        code.replace("if(fence)glDeleteSync(fence);", "", 1),
    ]
    for index, mutated in enumerate(fence_mutations, 1):
        if mutated == code or accepts_retire_fence(mutated):
            print(f"FAIL: retire-fence mutation {index} was not rejected")
            return 1

    c_code = compact(common_source)
    if accepts_recovery_chain_guard(c_code.replace("m_chain.OnQueueEviction()", "noop()"), source):
        print("FAIL: queue eviction chain-reset mutation was not rejected")
        return 1
    if accepts_recovery_chain_guard(common_source, code.replace("m_chain.OnCodecQueued(", "noop(")):
        print("FAIL: codec-queued watermark mutation was not rejected")
        return 1

    print("PASS: decoded crop bounds, GLsync retire guard, kVideoRecovery isolation & HTTPS contracts enforced; 10 regressions rejected")
    print("Scope: source contract only; MediaCodec, EGL and visual output were not executed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
