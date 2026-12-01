from pathlib import Path
import re
import sys

REPO = Path(__file__).resolve().parent.parent
SOURCE = REPO / "headset/app/src/main/cpp/media/video_decoder.cpp"


def compact(source: str) -> str:
    return re.sub(r"\s+", "", source)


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
        and "if(fence)glDeleteSync(fence);" in code
    )


def main() -> int:
    source = SOURCE.read_text(encoding="utf-8")
    if not accepts_crop(source):
        print("FAIL: decoded image crop does not enforce the shared bounds validator")
        return 1
    if not accepts_retire_fence(source):
        print("FAIL: VideoDecoder::Latch does not guard retired AImage reclamation with GLsync")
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
        code.replace("if(fence)glDeleteSync(fence);", "", 1),
    ]
    for index, mutated in enumerate(fence_mutations, 1):
        if mutated == code or accepts_retire_fence(mutated):
            print(f"FAIL: retire-fence mutation {index} was not rejected")
            return 1

    print("PASS: decoded crop bounds and GLsync retired-image guard enforced; 7 regressions rejected")
    print("Scope: source contract only; MediaCodec, EGL and visual output were not executed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
