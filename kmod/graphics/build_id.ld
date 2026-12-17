/* Keep the generated ELF note addressable in the loaded graphics module. */
SECTIONS
{
    .note.gnu.build-id :
    {
        HIDDEN(graphics_build_id_note = .);
        *(.note.gnu.build-id)
    }
}
INSERT BEFORE .dynsym;
