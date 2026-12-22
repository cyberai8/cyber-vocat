#!/usr/bin/env python3
"""
Build multiple spiffs assets partitions with different parameter combinations

This script calls build.py with different combinations of:
- text_fonts
- resolutions

And generates assets.bin files with names like:
font_puhui_common_20_4-360_360.bin

Usage:
    # Build all default resolutions
    ./build_all.py

    # Build specific resolutions
    ./build_all.py --resolution 360_360 320_240

    # Specify single output file
    ./build_all.py --output /path/to/output.bin

    # Combine both options
    ./build_all.py --resolution 360_360 --output /path/to/custom.bin

    # Override fonts path with environment variable
    FONTS_PATH=/custom/fonts/path ./build_all.py
"""

import os
import sys
import shutil
import subprocess
import argparse
import json
import struct
from pathlib import Path

# Fix Unicode encoding issues on Windows
if sys.platform == 'win32':
    # Set stdout encoding to UTF-8 on Windows
    if sys.stdout.encoding != 'utf-8':
        try:
            sys.stdout.reconfigure(encoding='utf-8')
        except (AttributeError, ValueError):
            # Fallback for older Python versions
            import io
            sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding='utf-8', errors='replace')

# ANSI color codes
class Colors:
    GREEN = '\033[92m'
    RED = '\033[91m'
    YELLOW = '\033[93m'
    BLUE = '\033[94m'
    ENDC = '\033[0m'
    BOLD = '\033[1m'

# Safe print function for Unicode characters on Windows
def safe_print(message):
    """Print message with fallback for Unicode encoding issues"""
    try:
        print(message)
    except UnicodeEncodeError:
        # Fallback to ASCII-safe characters
        message_ascii = message.replace('✓', '[OK]').replace('✗', '[FAIL]')
        print(message_ascii)

# Get script directory for relative path calculation
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_ROOT = os.path.dirname(os.path.dirname(SCRIPT_DIR))

# Base paths - can be overridden by external path
FONTS_BASE_PATH = PROJECT_ROOT
EMOTE_GFX_BASE_PATH = PROJECT_ROOT
BOARDS_BASE_PATH = PROJECT_ROOT
EXTERNAL_BASE_PATH = None  # External path prefix (default: None, use local)


def _struct_pack_string(string, max_len):
    left_num = max_len - len(string)
    out_bytes = bytearray()
    for char in string:
        out_bytes.extend(struct.pack('b', ord(char)))
    for _ in range(left_num):
        out_bytes.extend(struct.pack('x'))
    return bytes(out_bytes)


def _pack_models(model_path, out_file="srmodels.bin"):
    models = {}
    file_num = 0
    for root, dirs, _ in os.walk(model_path):
        for model_name in dirs:
            model_dir = os.path.join(root, model_name)
            model_files = {}
            for _, _, files in os.walk(model_dir):
                for file_name in files:
                    file_num += 1
                    file_path = os.path.join(model_dir, file_name)
                    with open(file_path, "rb") as fp:
                        model_files[file_name] = fp.read()
            if model_files:
                models[model_name] = model_files

    model_num = len(models)
    if model_num == 0:
        raise RuntimeError("No model files found for packaging")

    header_len = 4 + model_num * (32 + 4) + file_num * (32 + 4 + 4)
    out_bin = bytearray(struct.pack('I', model_num))
    data_bin = bytearray()

    for model_name in models:
        model_bin = bytearray(_struct_pack_string(model_name, 32))
        model_bin.extend(struct.pack('I', len(models[model_name])))
        for file_name in models[model_name]:
            file_data = models[model_name][file_name]
            model_bin.extend(_struct_pack_string(file_name, 32))
            model_bin.extend(struct.pack('I', header_len + len(data_bin)))
            model_bin.extend(struct.pack('I', len(file_data)))
            data_bin.extend(file_data)
        out_bin.extend(model_bin)

    output_path = os.path.join(model_path, out_file)
    with open(output_path, "wb") as fp:
        fp.write(out_bin + data_bin)
    return output_path


def _read_wakenet_from_sdkconfig(sdkconfig_path):
    if not sdkconfig_path or not os.path.exists(sdkconfig_path):
        return []
    models = []
    with open(sdkconfig_path, "r", encoding="utf-8") as fp:
        for line in fp:
            line = line.strip()
            if not line.startswith("CONFIG_SR_WN_"):
                continue
            if line.startswith("#"):
                continue
            if "_NONE" in line:
                continue
            key = line.split("=", 1)[0]
            if key.endswith("_MULTI"):
                key = key[:-6]
            models.append(key.split("_SR_WN_")[-1].lower())
    return models


def _build_dynamic_wakenet_file(sdkconfig_path, esp_sr_model_path, build_dir):
    model_names = _read_wakenet_from_sdkconfig(sdkconfig_path)
    if not model_names or not esp_sr_model_path:
        return None

    source_root = os.path.join(esp_sr_model_path, "wakenet_model")
    if not os.path.isdir(source_root):
        return None

    tmp_model_root = os.path.join(build_dir, "wakenet_dynamic")
    if os.path.exists(tmp_model_root):
        shutil.rmtree(tmp_model_root, ignore_errors=True)
    os.makedirs(tmp_model_root, exist_ok=True)

    copied = 0
    for model_name in model_names:
        src = os.path.join(source_root, model_name)
        dst = os.path.join(tmp_model_root, model_name)
        if os.path.isdir(src):
            shutil.copytree(src, dst, dirs_exist_ok=True)
            copied += 1
        else:
            print(f"{Colors.YELLOW}Warning: Selected wake model not found: {src}{Colors.ENDC}")

    if copied == 0:
        return None

    generated = _pack_models(tmp_model_root, "srmodels.bin")
    print(f"{Colors.GREEN}Generated dynamic wake model: {generated}{Colors.ENDC}")
    return generated

def ensure_dir(directory):
    """Ensure directory exists, create if not"""
    os.makedirs(directory, exist_ok=True)


def get_file_path(base_dir, filename):
    """Get full path for a file, handling 'none' case"""
    if filename == "none":
        return None
    return os.path.join(base_dir, f"{filename}.bin" if not filename.startswith("emojis_") else filename)


def find_path_in_bases(*path_parts, external_base=None, local_base=None):
    """
    Find path in external base first, then fallback to local base.

    Args:
        *path_parts: Path components to join
        external_base: External base path (optional)
        local_base: Local base path (default: PROJECT_ROOT)

    Returns:
        Full path if found, None otherwise
    """
    if local_base is None:
        local_base = PROJECT_ROOT

    # Try external path first if provided
    if external_base:
        external_path = os.path.join(external_base, *path_parts)
        if os.path.exists(external_path):
            return external_path

    # Fallback to local path
    local_path = os.path.join(local_base, *path_parts)
    if os.path.exists(local_path):
        return local_path

    # Return local path even if it doesn't exist (for creation)
    return local_path


def build_assets(text_font, resolution_name, emoji_collection, wakenet_model=None, build_dir=None, final_dir=None, output_filename=None, name_length=None, external_base=None):
    """Build assets.bin using build.py with given parameters"""

    # Prepare arguments for build.py
    cmd = [sys.executable, "build.py"]

    if text_font != "none":
        # Try external path first, then local
        text_font_path = find_path_in_bases('font', f"{text_font}.bin",
                                           external_base=external_base,
                                           local_base=FONTS_BASE_PATH)
        cmd.extend(["--text_font", text_font_path])

    # Find emoji collection path (try external first, then local)
    res_path = find_path_in_bases(emoji_collection,
                                  external_base=external_base,
                                  local_base=EMOTE_GFX_BASE_PATH)
    cmd.extend(["--res_path", res_path])

    # Find resolution path (try external first, then local)
    resolution_path = find_path_in_bases(resolution_name,
                                        external_base=external_base,
                                        local_base=BOARDS_BASE_PATH)
    cmd.extend(["--resolution", resolution_path])

    # Find wakenet model path if specified
    if wakenet_model != "none":
        if os.path.isabs(wakenet_model) and os.path.exists(wakenet_model):
            wakenet_path = wakenet_model
        else:
            # Try to find wakenet model in wakenet directory
            wakenet_path = find_path_in_bases('wakenet', wakenet_model,
                                            external_base=external_base,
                                            local_base=PROJECT_ROOT)
        if wakenet_path and os.path.exists(wakenet_path):
            cmd.extend(["--wakenet_model", wakenet_path])
        else:
            print(f"{Colors.YELLOW}Warning: Wakenet model not found: {wakenet_model} (searched: {wakenet_path}){Colors.ENDC}")

    if name_length:
        cmd.extend(["--name_length", name_length])

    # Prepare display info
    display_info = f"{resolution_name}_{text_font}_{emoji_collection}_{wakenet_model}"
    print(f"{Colors.GREEN}Building: {display_info}{Colors.ENDC}")
    # print(f"Command: {' '.join(cmd)}")

    try:
        # Run build.py
        result = subprocess.run(cmd, check=True, cwd=os.path.dirname(__file__))

        # Generate output filename
        if output_filename:
            output_name = output_filename
        else:
            output_name = f"{resolution_name}.bin"

        # Copy generated assets.bin to final directory with new name
        src_path = os.path.join(build_dir, "output", "assets.bin")
        dst_path = os.path.join(final_dir, output_name)

        if os.path.exists(src_path):
            shutil.copy2(src_path, dst_path)
            abs_dst_path = os.path.abspath(dst_path)
            safe_print(f"{Colors.GREEN}✓ Generated: {abs_dst_path}{Colors.ENDC}")
            return True
        else:
            safe_print(f"{Colors.RED}✗ Error: generated assets.bin not found{Colors.ENDC}")
            return False

    except subprocess.CalledProcessError as e:
        safe_print(f"{Colors.RED}✗ Build failed: {e}{Colors.ENDC}")
        return False
    except Exception as e:
        safe_print(f"{Colors.RED}✗ Unknown error: {e}{Colors.ENDC}")
        return False


def load_resolution_config(resolution_name, external_base=None):
    """Load configuration from resolution directory (try external first, then local)"""
    config_path = find_path_in_bases(resolution_name, "config.json",
                                     external_base=external_base,
                                     local_base=BOARDS_BASE_PATH)

    if not os.path.exists(config_path):
        print(f"Warning: Config file not found: {config_path}")
        return None, None, None

    try:
        with open(config_path, 'r', encoding='utf-8') as f:
            config = json.load(f)

        text_font = config.get('text_font', 'none')
        emoji_collection = config.get('emoji_collection', 'emoji_large')
        wakenet_model = config.get('wakenet_model', 'none')

        return text_font, emoji_collection, wakenet_model
    except Exception as e:
        print(f"Error loading config file {config_path}: {e}")
        return None, None, None


def main():
    # Parse command line arguments
    parser = argparse.ArgumentParser(description='Build multiple SPIFFS assets partitions')
    parser.add_argument('--resolution', nargs='+', help='List of resolution directories to build (e.g., 360_360 320_240)')
    parser.add_argument('--output', help='Output file path for generated .bin file (default: build/final/{resolution}_{font}_{emoji}.bin)')
    parser.add_argument('--name_length', help='Name length for assets (optional, default: "32")')
    parser.add_argument('--external_path', help='External base path prefix for finding resources (default: use local paths only). Searches external path first, then falls back to local.')
    parser.add_argument('--sdkconfig', help='Path to sdkconfig for dynamic wake model selection')
    parser.add_argument('--esp_sr_model_path', help='Path to esp-sr model directory')
    args = parser.parse_args()

    # Get external base path if provided
    external_base = None
    if args.external_path:
        external_base = os.path.abspath(args.external_path)
        if not os.path.isdir(external_base):
            print(f"{Colors.RED}Warning: External path does not exist: {external_base}{Colors.ENDC}")
            print(f"{Colors.YELLOW}Will use local paths only.{Colors.ENDC}")
            external_base = None

    # Print parsed arguments
    print(f"{Colors.GREEN}Build Configuration:{Colors.ENDC}")
    print(f"  Resolution: {args.resolution if args.resolution else 'default (360_360, 320_240, 1024_600)'}")
    print(f"  Output: {args.output if args.output else 'default (build/final/{{resolution}}.bin)'}")
    print(f"  Name Length: {args.name_length if args.name_length else '32'}")
    print(f"  External Path: {external_base if external_base else 'None (using local paths only)'}")
    print(f"  SDKConfig: {args.sdkconfig if args.sdkconfig else 'None'}")
    print(f"  ESP-SR Model Path: {args.esp_sr_model_path if args.esp_sr_model_path else 'None'}")

    # Use command line resolutions or default
    resolutions = args.resolution if args.resolution else [
        "360_360",
        "320_240",
        "1024_600",
    ]

    # Get script directory
    script_dir = os.path.dirname(os.path.abspath(__file__))

    # Set directory paths
    build_dir = os.path.join(script_dir, "build/face")

    if args.output:
        # Single output file specified
        final_dir = os.path.dirname(args.output)
        output_filename = os.path.basename(args.output)
        ensure_dir(final_dir)
    else:
        # Default: multiple files in build/final directory
        final_dir = os.path.join(script_dir, "build", "final")
        output_filename = None
        ensure_dir(build_dir)
        ensure_dir(final_dir)

    # Track successful builds
    successful_builds = 0

    # Calculate total combinations
    total_combinations = 0

    dynamic_wakenet_file = _build_dynamic_wakenet_file(args.sdkconfig, args.esp_sr_model_path, build_dir)

    # Build all combinations with resolutions
    for resolution_name in resolutions:
        # Load configuration for this resolution (try external first, then local)
        text_font, emoji_collection, wakenet_model = load_resolution_config(resolution_name, external_base=external_base)

        if text_font is None or emoji_collection is None:
            print(f"Skipping resolution {resolution_name} due to config error")
            continue

        total_combinations += 1

        selected_wakenet = dynamic_wakenet_file if dynamic_wakenet_file else wakenet_model
        if build_assets(text_font, resolution_name, emoji_collection, selected_wakenet, build_dir, final_dir, output_filename, args.name_length, external_base):
            successful_builds += 1

    print(f"{Colors.GREEN}Completed! Builds: {successful_builds}/{total_combinations}{Colors.ENDC}")


if __name__ == "__main__":
    main()


