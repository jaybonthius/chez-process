;; The binding calls the C a program is linked with, and a file's only
;; where there is none.
(import (except (chezscheme) process) (process) (check))

(define (object-base address)
  (let ([info (make-bytevector 32 0)])
    ((foreign-procedure "dladdr" (uptr u8*) int) address info)
    (bytevector-u64-native-ref info 8)))

(define (in-program? name)
  (= (object-base (foreign-entry name)) (object-base (foreign-entry "(cs)load_shared_object"))))

(test "the C is the program's own exactly when it is linked with it"
  (check-equal? (equal? (getenv "CHEZ_PROCESS_LINKED") "required") (in-program? "chez_process_spec_new"))
  (check (pair? (environment-variables))))

(test-exit)
