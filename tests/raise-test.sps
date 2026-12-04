(import (chezscheme) (process) (check) (support))

;; A quit can come as a continuable raise from a timer, which lands
;; wherever the timer finds the code. A guard with no clause for it, inside
;; one that has one, re-raises by re-entering the raise's dynamic extent,
;; so a winder inside runs twice.
(define armed #f)

(timer-interrupt-handler
  (lambda ()
    (when armed
      (set! armed #f)
      (raise-continuable 'quit))))

(define (raised-during k thunk)
  (guard (c [(symbol? c) #t])
    (guard (c [(string? c) #f])
      (set! armed #t)
      (set-timer (+ 1 (mod (* k 7919) 997)))
      (thunk)
      (set! armed #f)
      #f)))

(test "a raise re-raised by a guard while a process's priority is read leaves its memory whole"
  (do ([k 0 (+ k 1)]) ((= k 2000))
    (raised-during k (lambda () (do ([i 0 (+ i 1)]) ((= i 100)) (pid-priority (get-process-id))))))
  (check (fixnum? (pid-priority (get-process-id)))))

(test "a raise re-raised by a guard while a process's output is gathered leaves its memory whole"
  (do ([k 0 (+ k 1)]) ((= k 300))
    (raised-during k (lambda () (run-process "echo" '("x") "in"))))
  (check-equal? "x\n" (utf8->string (process-result-stdout (run-process "echo" '("x"))))))

(test-exit)
