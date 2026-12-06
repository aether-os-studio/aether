{
  pkgs ? import <nixpkgs> { },
}:
let
  llvm = pkgs.llvmPackages;
  buildPython = pkgs.python3.withPackages (ps: [
    ps.colorama
    ps.jsonschema
    ps.pyyaml
    ps.zstandard
    ps.jinja2
    ps.mako
    ps.packaging
  ]);
in
pkgs.mkShell {
  packages = [
    llvm.clang-unwrapped
    llvm.lld
    llvm.llvm
    pkgs.clang-tools
    pkgs.gnumake
    pkgs.qemu
    pkgs.iperf3
    pkgs.dnsmasq
    pkgs.iproute2
    pkgs.util-linux
    pkgs.grub2
    pkgs.xorriso
    pkgs.python3
    pkgs.dtc
    pkgs.e2fsprogs
    pkgs.glib.dev
    pkgs.glibc.bin
    pkgs.shared-mime-info
    pkgs.systemd
    pkgs.p11-kit
    pkgs.cpio
    buildPython
    pkgs.gcc
    pkgs.pkgsCross.riscv64.stdenv.cc
    pkgs.pkgsCross.riscv32.stdenv.cc
    pkgs.pkgsCross.aarch64-multiplatform.stdenv.cc
    pkgs.mtools
    pkgs.dosfstools
    pkgs.expat
    pkgs.meson
    pkgs.ninja
    pkgs.flex
    pkgs.bison
    pkgs.bc
    pkgs.pkg-config
    pkgs.openssl.dev
  ];
  PYTHON = "${buildPython}/bin/python3";
}
