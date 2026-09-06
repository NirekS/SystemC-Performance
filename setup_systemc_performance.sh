#!/bin/bash

set -e

BASE_DIR="$(cd "$(dirname "$0")" && pwd)"

HOME_ZIP="$BASE_DIR/systemc_performance_home.zip"
#INSTALL_ZIP="$BASE_DIR/systemc_performance_install.zip"

echo "Extracting SystemC files..."

unzip -q -o "$HOME_ZIP" -d "$BASE_DIR"
#unzip -q -o "$INSTALL_ZIP" -d "$BASE_DIR"

export SYSTEMC_HOME_PERFORMANCE="$BASE_DIR/systemc-301_performance"

echo ""
echo "SYSTEMC_HOME_PERFORMANCE=$SYSTEMC_HOME_PERFORMANCE"
echo ""

echo "SystemC performance environment ready."
