/* A pad at the end of the read-only data (vita/build.sh, cmake -DELF_PAD=N): the data segment starts at
 * the 64 KB boundary after the code segment (the SDK's linker script), and vita-elf-create puts about
 * 3.6 KB of module data at the end of the code segment; when the code ends closer than that to the
 * boundary it fails ("segment 1 overlaps"). build.sh then builds again with an 8 KB pad, which moves
 * the end out of that window. */
#ifndef ELF_PAD
#define ELF_PAD 0
#endif
#if ELF_PAD > 0
__attribute__((used)) const unsigned char nights_elf_pad[ELF_PAD] = {1};
#else
typedef int nights_elf_pad_none;
#endif
