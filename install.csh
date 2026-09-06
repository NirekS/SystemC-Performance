#!/bin/bash

set -e

echo "=========================================="
echo " SystemC 3.0.1 Performance Installation"
echo "=========================================="

# --------------------------------------------------
# Base directory
# --------------------------------------------------

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

echo ""
echo "Base directory:"
echo "  $SCRIPT_DIR"

# --------------------------------------------------
# Paths
# --------------------------------------------------

SYSTEMC_VERSION="3.0.1"

SYSTEMC_TARBALL="$SCRIPT_DIR/systemc-${SYSTEMC_VERSION}.tar.gz"
SYSTEMC_SRC="$SCRIPT_DIR/systemc-${SYSTEMC_VERSION}"
SYSTEMC_BUILD="$SYSTEMC_SRC/build"

INSTALL_DIR="$SCRIPT_DIR/systemc-301_performance"

PERFORMANCE_ZIP="$SCRIPT_DIR/systemc_performance_files.zip"
PERFORMANCE_TMP="$SCRIPT_DIR/systemc_performance_files"

DOWNLOAD_URL="https://github.com/accellera-official/systemc/archive/refs/tags/3.0.1.tar.gz"

# --------------------------------------------------
# Check performance ZIP
# --------------------------------------------------

echo ""
echo "Checking performance ZIP..."

if [ ! -f "$PERFORMANCE_ZIP" ]; then
    echo ""
    echo "ERROR: systemc_performance_files.zip not found."
    echo ""
    echo "Expected:"
    echo "  $PERFORMANCE_ZIP"
    echo ""
    exit 1
fi

echo "Found:"
echo "  $PERFORMANCE_ZIP"

# --------------------------------------------------
# Download SystemC
# --------------------------------------------------

echo ""
echo "=========================================="
echo " Downloading SystemC 3.0.1"
echo "=========================================="

if [ -f "$SYSTEMC_TARBALL" ]; then
    echo ""
    echo "SystemC archive already exists:"
    echo "  $SYSTEMC_TARBALL"
    echo ""
    echo "Skipping download."
else
    wget \
        --tries=5 \
        --waitretry=5 \
        --timeout=30 \
        -O "$SYSTEMC_TARBALL" \
        "$DOWNLOAD_URL"

    echo ""
    echo "SystemC download completed."
fi

echo ""
echo "=========================================="
echo " Extracting SystemC 3.0.1"
echo "=========================================="

if [ -d "$SYSTEMC_SRC/src" ]; then

    echo ""
    echo "SystemC source directory already exists:"
    echo "  $SYSTEMC_SRC"
    echo ""
    echo "Skipping extraction."

else

    echo ""
    echo "Extracting:"
    echo "  $SYSTEMC_TARBALL"

    tar xzf "$SYSTEMC_TARBALL"

    echo ""
    echo "SystemC extracted successfully."

fi

# --------------------------------------------------
# Extract performance ZIP
# --------------------------------------------------

echo ""
echo "=========================================="
echo " Extracting Performance Modifications"
echo "=========================================="

rm -rf "$PERFORMANCE_TMP"
mkdir -p "$PERFORMANCE_TMP"

unzip -q "$PERFORMANCE_ZIP" -d "$PERFORMANCE_TMP"

# --------------------------------------------------
# Find modified SystemC source
# --------------------------------------------------

if [ -d "$PERFORMANCE_TMP/custom_systemc/systemc-3.0.1/src" ]; then

    PERFORMANCE_SRC="$PERFORMANCE_TMP/custom_systemc/systemc-3.0.1"

elif [ -d "$PERFORMANCE_TMP/systemc_performance_files/custom_systemc/systemc-3.0.1/src" ]; then

    PERFORMANCE_SRC="$PERFORMANCE_TMP/systemc_performance_files/custom_systemc/systemc-3.0.1"

else

    echo ""
    echo "ERROR: Invalid performance ZIP structure."
    echo ""
    echo "Expected:"
    echo "  custom_systemc/systemc-3.0.1/src/"
    echo ""
    echo "ZIP contents:"
    find "$PERFORMANCE_TMP" -maxdepth 4 -type d
    echo ""
    exit 1
fi

echo ""
echo "Performance source:"
echo "  $PERFORMANCE_SRC"

# --------------------------------------------------
# Files to replace
# --------------------------------------------------

FILES=(
    "src/CMakeLists.txt"
    "src/sysc/kernel/sc_method_process.cpp"
    "src/sysc/kernel/sc_method_process.h"
    "src/sysc/kernel/sc_process.cpp"
    "src/sysc/kernel/sc_simcontext.cpp"
    "src/sysc/kernel/sc_simcontext.h"
    "src/sysc/kernel/sc_thread_process.cpp"
    "src/sysc/kernel/sc_thread_process.h"
    "src/systemc"
    "src/sysc/kernel/sc_process_callback_if.h"
    "src/sysc/kernel/sc_process_callback_registry.h"
    "src/sysc/kernel/sc_process_callback_registry.cpp"
)

# --------------------------------------------------
# Apply modifications
# --------------------------------------------------

echo ""
echo "=========================================="
echo " Applying Performance Modifications"
echo "=========================================="

for FILE in "${FILES[@]}"; do

    SOURCE_FILE="$PERFORMANCE_SRC/$FILE"
    DEST_FILE="$SYSTEMC_SRC/$FILE"

    if [ ! -f "$SOURCE_FILE" ]; then
        echo ""
        echo "ERROR: File missing from ZIP:"
        echo "  $FILE"
        exit 1
    fi

    mkdir -p "$(dirname "$DEST_FILE")"

    cp "$SOURCE_FILE" "$DEST_FILE"

    # Convert Windows CRLF to Linux LF
    sed -i 's/\r$//' "$DEST_FILE"

    echo "  Replaced: $FILE"

done

echo ""
echo "Performance modifications applied successfully."

# --------------------------------------------------
# Create build directory
# --------------------------------------------------

echo ""
echo "=========================================="
echo " Creating Build Directory"
echo "=========================================="

rm -rf "$SYSTEMC_BUILD"
mkdir -p "$SYSTEMC_BUILD"

cd "$SYSTEMC_BUILD"

# --------------------------------------------------
# CMake configuration
# --------------------------------------------------

echo ""
echo "=========================================="
echo " Configuring SystemC"
echo "=========================================="

echo ""
echo "Source directory:"
echo "  $SYSTEMC_SRC"

echo "Build directory:"
echo "  $SYSTEMC_BUILD"

echo "Install directory:"
echo "  $INSTALL_DIR"

echo ""
echo "C++ Standard    : C++20"
echo "Build Type      : Release"
echo "Shared Library  : ON"

cmake "$SYSTEMC_SRC" \
    -DCMAKE_CXX_STANDARD=20 \
    -DCMAKE_CXX_STANDARD_REQUIRED=ON \
    -DCMAKE_CXX_EXTENSIONS=OFF \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=ON \
    -DCMAKE_INSTALL_PREFIX="$INSTALL_DIR"

# --------------------------------------------------
# Build
# --------------------------------------------------

echo ""
echo "=========================================="
echo " Building SystemC"
echo "=========================================="

make -j"$(nproc)"

# --------------------------------------------------
# Install
# --------------------------------------------------

echo ""
echo "=========================================="
echo " Installing SystemC"
echo "=========================================="

make install

# --------------------------------------------------
# Verify
# --------------------------------------------------

echo ""
echo "=========================================="
echo " Verifying Installation"
echo "=========================================="

if [ ! -f "$INSTALL_DIR/lib/libsystemc.so" ]; then
    echo ""
    echo "ERROR: libsystemc.so was not installed."
    exit 1
fi

if [ ! -d "$INSTALL_DIR/include" ]; then
    echo ""
    echo "ERROR: Include directory was not installed."
    exit 1
fi

echo ""
echo "SystemC installation successful."

# --------------------------------------------------
# Summary
# --------------------------------------------------

echo ""
echo "=========================================="
echo " Installation Completed"
echo "=========================================="

echo ""
echo "SystemC source:"
echo "  $SYSTEMC_SRC"

echo ""
echo "Build directory:"
echo "  $SYSTEMC_BUILD"

echo ""
echo "Installation directory:"
echo "  $INSTALL_DIR"

echo ""
echo "Include path:"
echo "  $INSTALL_DIR/include"

echo ""
echo "Library:"
echo "  $INSTALL_DIR/lib/libsystemc.so"

echo ""
echo "=========================================="
