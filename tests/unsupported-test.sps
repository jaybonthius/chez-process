;; Where the system starts programs, a spawn is never refused for that;
;; make test-ios runs this on one that starts none.
(import (chezscheme) (process) (check) (support))

(define spawns? (not (equal? (getenv "CHEZ_PROCESS_SPAWNS") "no")))

(define (raised thunk)
  (guard (c [#t c]) (thunk) #f))

(define (refused? who program thunk)
  (let ([c (raised thunk)])
    (and (spawn-unsupported-error? c)
         (spawn-error? c)
         (error? c)
         (eq? who (condition-who c))
         (equal? program (spawn-error-program c))
         (string-contains? (condition-message c) "this system starts no programs"))))

(test "a spawn is refused with a condition of its own exactly where nothing can start"
  (check-equal? (not spawns?) (refused? 'spawn-process "true" (lambda () (process-wait (spawn-process "true" '())))))
  (check-equal? (not spawns?) (refused? 'run-process "true" (lambda () (run-process "true" '())))))

(test "a program that does not exist is refused the same way there"
  (check-equal? (not spawns?)
    (refused? 'spawn-process "no-such-program-xyz" (lambda () (spawn-process "no-such-program-xyz" '())))))

(test "the arguments are checked first"
  (check-raises assertion-violation? (spawn-process 'true '())))

(test "the rest of the library works"
  (check-equal? (getenv "PATH") (cdr (assoc "PATH" (environment-variables))))
  (check (pid-alive? (get-process-id))))

(test-exit)
