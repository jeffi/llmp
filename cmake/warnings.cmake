# Shared warning baseline (00-infra.md §2). Relax per-file only with a comment.
# -Werror is added only when LLMP_WERROR=ON, which CI passes; local runs skip it.
function(llmp_warnings target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wshadow -Wconversion)
  if(LLMP_WERROR)
    target_compile_options(${target} PRIVATE -Werror)
  endif()
endfunction()
