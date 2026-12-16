package=native_meson
$(package)_version=1.5.0
$(package)_download_path=https://github.com/mesonbuild/meson/releases/download/$($(package)_version)
$(package)_file_name=meson-$($(package)_version).tar.gz
$(package)_sha256_hash=45d7b8653c1e5139df35b33be2dd5b2d040c5b2c6129f9a7c890d507e33312b8

# Meson's source launcher locates mesonbuild next to its resolved path.
# Keep both together and relocatable, without invoking setuptools or pip.
define $(package)_stage_cmds
  mkdir -p "$($(package)_staging_prefix_dir)/bin" "$($(package)_staging_prefix_dir)/libexec/meson" && \
  cp -R meson.py mesonbuild "$($(package)_staging_prefix_dir)/libexec/meson/" && \
  chmod 755 "$($(package)_staging_prefix_dir)/libexec/meson/meson.py" && \
  ln -s ../libexec/meson/meson.py "$($(package)_staging_prefix_dir)/bin/meson" && \
  PYTHONDONTWRITEBYTECODE=1 "$($(package)_staging_prefix_dir)/bin/meson" --version
endef
