# Mirrors <SRC_DIR> into <DST_DIR> so the editor's Template-Projects folder
# always matches the source tree: new/edited templates are copied, and
# templates that were renamed or deleted in the source are removed.
#
# Usage: cmake -DSRC_DIR=<dir> -DDST_DIR=<dir> -P SyncTemplateProjects.cmake
# A missing SRC_DIR is not an error: DST_DIR is left as an empty folder.

if(NOT DST_DIR)
    message(FATAL_ERROR "SyncTemplateProjects: DST_DIR is required")
endif()

if(EXISTS "${DST_DIR}")
    file(REMOVE_RECURSE "${DST_DIR}")
endif()
file(MAKE_DIRECTORY "${DST_DIR}")

if(SRC_DIR AND IS_DIRECTORY "${SRC_DIR}")
    file(GLOB _template_entries LIST_DIRECTORIES true "${SRC_DIR}/*")
    if(_template_entries)
        file(COPY ${_template_entries} DESTINATION "${DST_DIR}")
    endif()
endif()
