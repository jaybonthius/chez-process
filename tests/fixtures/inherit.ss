(import (chezscheme) (process))

;; The sanitizer build preloads its runtimes into this Chez; the shell is
;; not built for them and fails to load with them.
(load-shared-object #f)
((foreign-procedure "unsetenv" (string) int) "LD_PRELOAD")

(exit
  (exit-status-code
    (process-wait
      (spawn-process "sh" '("-c" "echo out; echo err >&2; cat")
        (process-options [stdin 'inherit] [stdout 'inherit] [stderr 'inherit])))))
