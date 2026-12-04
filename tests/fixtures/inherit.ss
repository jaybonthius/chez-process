(import (chezscheme) (process))

(exit
  (exit-status-code
    (process-wait
      (spawn-process "sh" '("-c" "echo out; echo err >&2; cat")
        (process-options [stdin 'inherit] [stdout 'inherit] [stderr 'inherit])))))
