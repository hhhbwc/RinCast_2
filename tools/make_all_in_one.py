#!/usr/bin/env python3
import argparse
import hashlib
import shutil
from pathlib import Path

DEFAULT_REPO = Path(__file__).resolve().parent.parent
DEFAULT_DESKTOP = Path.home() / "Desktop"

files_to_embed = [
    ('headset/app/src/main/cpp/xr/xr_input.cpp', 'cpp', '头显端 6DoF 控制器绑定与三级降级自适应'),
    ('headset/app/src/main/cpp/xr/xr_loader.cpp', 'cpp', '头显端 OpenXR 运行时加载器三级容灾回退'),
    ('headset/app/src/main/cpp/headsets/headset.h', 'cpp', '多品牌头显抽象基类定义与 Profile'),
    ('headset/app/src/main/cpp/headsets/headset.cpp', 'cpp', '多品牌头显工厂与通用 Controller 列表'),
    ('headset/app/src/main/cpp/media/video_decoder.cpp', 'cpp', 'AImageReader 显存缓冲降级与硬解流水线'),
    ('headset/app/src/main/java/app/rincast/vr/MainActivity.java', 'java', 'Android 10/11 USB Tethering 兼容'),
    ('headset/app/src/main/cpp/platform/jni_bridge.cpp', 'cpp', 'JNI 异常清除屏障保护'),
    ('headset/app/src/main/cpp/app/app.cpp', 'cpp', 'USB 网络自愈防开机死循环与主业务循环'),
    ('headset/app/src/main/cpp/app/screens.cpp', 'cpp', 'UI 设置面板 (已修复 nullptr 崩溃)'),
    ('headset/app/src/main/AndroidManifest.xml', 'xml', '全品牌 3D Launcher 与权限清单'),
    ('pc/driver-openvr/src/layer_reproj.h', 'cpp', 'SteamVR 菜单抖动修复：多图层反向姿态重投影纯数学'),
    ('pc/driver-openvr/src/driver.cpp', 'cpp', 'SteamVR DirectMode 驱动主实现与图层重投影合成'),
    ('shared/include/rc/protocol.h', 'cpp', '跨端协议与数据包线格式定义 (冻结契约)')
]


def _safe_copy(src: Path, dst: Path, label: str) -> None:
    if not dst.parent.is_dir():
        print(f'Skip {label}: target directory missing ({dst.parent})')
        return
    try:
        shutil.copy2(src, dst)
        print(f'Copied to {label}: {dst}')
    except OSError as exc:
        print(f'Warn: failed to copy to {label} ({dst}): {exc}')


def main() -> int:
    parser = argparse.ArgumentParser(description='Generate RinCast ALL-IN-ONE source review markdown.')
    parser.add_argument('--repo', type=Path, default=DEFAULT_REPO, help='repository root directory')
    parser.add_argument('--out-dir', type=Path, default=None, help='output directory (default: <repo>/dist)')
    parser.add_argument('--desktop-dir', type=Path, default=DEFAULT_DESKTOP, help='optional Desktop copy directory')
    parser.add_argument('--artifact-dir', type=Path, default=None, help='optional artifact copy directory')
    args = parser.parse_args()

    repo = args.repo.resolve()
    dist = (args.out_dir or (repo / 'dist')).resolve()
    dist.mkdir(parents=True, exist_ok=True)
    out_md = dist / 'RinCast-Source-Review-ALL-IN-ONE.md'

    embedded_count = 0
    missing_files: list[str] = []

    with open(out_md, 'w', encoding='utf-8') as out:
        out.write('# RinCast 全量核心源代码展开版 (供 Web 端 AI 直接审阅)\n\n')
        out.write('> 本文件专为 Web 端 AI（ChatGPT、Claude、Kimi 等）设计，已将所有近期重构与跨品牌通用化改造的**完整源代码正文、逐行代码、架构逻辑**全部平铺展开在单个文件中，直接上传本文件即可让 Web 端 AI 进行全文代码审查与诊断。\n\n')
        out.write('---\n\n')
        out.write('## 目录索引\n\n')
        for rel, lang, desc in files_to_embed:
            anchor = rel.replace('/', '').replace('.', '')
            out.write(f'- [{rel}](#{anchor}) ：{desc}\n')
        out.write('\n---\n\n')

        for rel, lang, desc in files_to_embed:
            fpath = repo / rel
            if not fpath.is_file() or fpath.is_symlink():
                missing_files.append(rel)
                print(f'Warn: missing or symlink source file skipped: {fpath}')
                continue
            content = fpath.read_text(encoding='utf-8', errors='replace')
            lines = content.splitlines()
            anchor = rel.replace('/', '').replace('.', '')
            out.write(f'<a id="{anchor}"></a>\n\n')
            out.write(f'## 源码文件：`{rel}`\n')
            out.write(f'**功能说明**：{desc}（共 {len(lines)} 行，SHA-256: `{hashlib.sha256(content.encode("utf-8")).hexdigest()}`）\n\n')
            out.write(f'```{lang}\n')
            out.write(content)
            if not content.endswith('\n'):
                out.write('\n')
            out.write('```\n\n---\n\n')
            embedded_count += 1

    sz = out_md.stat().st_size
    print(f'Generated ALL-IN-ONE: {out_md} ({sz} bytes, {embedded_count}/{len(files_to_embed)} files)')
    if missing_files:
        print(f'Missing source files: {", ".join(missing_files)}')

    desktop = args.desktop_dir.resolve()
    _safe_copy(out_md, desktop / 'RinCast-Source-Review-ALL-IN-ONE.md', 'Desktop')
    _safe_copy(out_md, desktop / 'RinCast-Source-Review-ALL-IN-ONE.txt', 'Desktop (.txt)')
    if args.artifact_dir is not None:
        _safe_copy(out_md, args.artifact_dir.resolve() / 'RinCast-Source-Review-ALL-IN-ONE.md', 'artifacts')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
