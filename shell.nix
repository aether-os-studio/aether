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
    pkgs.autoconf
    pkgs.jdk25_headless
    pkgs.zip
    pkgs.unzip
    pkgs.qemu
    pkgs.iproute2
    pkgs.util-linux
    pkgs.grub2
    pkgs.xorriso
    pkgs.python3
    pkgs.dtc
    pkgs.e2fsprogs
    pkgs.cpio
    buildPython
    pkgs.gcc
    pkgs.pkgsCross.riscv64.stdenv.cc
    pkgs.pkgsCross.riscv32.stdenv.cc
    pkgs.pkgsCross.aarch64-multiplatform.stdenv.cc
    pkgs.mtools
    pkgs.dosfstools
    pkgs.gperf
    pkgs.gptfdisk
    pkgs.xkbcomp
    pkgs.expat
    pkgs.flex
    pkgs.bison
    pkgs.glslang
    pkgs.bc
    pkgs.pkg-config
    pkgs.openssl.dev
  ];
  PYTHON = "${buildPython}/bin/python3";
}
