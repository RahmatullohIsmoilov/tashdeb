# Puts every languages/*.txt into a C++ file, so that Tashdeb stays a single program.
function(tashdeb_embed_languages folder output)
  file(GLOB files CONFIGURE_DEPENDS "${folder}/*.txt")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${files})
  set(arrays "")
  set(entries "")
  set(count 0)
  foreach(file IN LISTS files)
    get_filename_component(code "${file}" NAME_WLE)
    if(NOT code MATCHES "^[a-z][a-z][a-z]?(_[A-Z][A-Za-z]+)?$")
      message(FATAL_ERROR
        "${file}: name it after the language, such as uz.txt, or pt_BR.txt for one country.")
    endif()
    file(READ "${file}" hex HEX)
    string(REGEX REPLACE "(..)" "0x\\1," bytes "${hex}")
    string(REGEX REPLACE "(0x..,0x..,0x..,0x..,0x..,0x..,0x..,0x..,)" "\\1\n" bytes "${bytes}")
    string(APPEND arrays "constexpr unsigned char kFile${count}[] = {\n${bytes}0};\n")
    string(APPEND entries "    {\"${code}\", {reinterpret_cast<const char*>(kFile${count}), sizeof(kFile${count}) - 1}},\n")
    math(EXPR count "${count} + 1")
  endforeach()
  file(CONFIGURE OUTPUT "${output}" @ONLY CONTENT [[
// Made by cmake/EmbedLanguages.cmake from languages/*.txt.
#include "ui/language.hpp"

namespace tashdeb {
namespace {
@arrays@}  // namespace

std::span<const LanguageFile> embedded_languages() {
    static const LanguageFile files[] = {
@entries@    };
    return files;
}

}  // namespace tashdeb
]])
endfunction()
