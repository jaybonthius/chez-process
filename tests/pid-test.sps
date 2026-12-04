(import (chezscheme) (process) (check) (support))

(test "pid-signal! signals a process by its id, and a process gone is #f"
  (let* ([p (spawn-process "sleep" '("60"))] [pid (process-id p)])
    (check-equal? #t (pid-signal! pid 'term))
    (check-equal? 15 (exit-status-signal (process-wait p)))
    (check-equal? #f (pid-signal! pid 'term))))

(test "pid-signal! takes a signal's number, as process-signal! does"
  (let ([p (spawn-process "sleep" '("60"))])
    (check-equal? #t (pid-signal! (process-id p) 9))
    (check-equal? 9 (exit-status-signal (process-wait p)))))

(test "signalling a process of another user raises a system error"
  (check-raises system-error? (pid-signal! 1 'term))
  (check-equal? 1 (guard (c [(system-error? c) (system-error-errno c)]) (pid-signal! 1 'term))))

(test "pid-alive? is true for a running process, a zombie and another user's, and #f once reaped"
  (let* ([p (spawn-process "sh" '("-c" "exit 0"))] [pid (process-id p)])
    (check-equal? #t (pid-alive? pid))
    (let loop ([tries 0])
      (when (and (< tries 500) (not (eqv? #\Z (process-state pid))))
        (sleep (seconds 0.01))
        (loop (+ tries 1))))
    (check-equal? #t (pid-alive? pid))
    (process-wait p)
    (check-equal? #f (pid-alive? pid)))
  (check-equal? #t (pid-alive? 1))
  (check-raises assertion-violation? (pid-alive? 0)))

;; A child starts with this process's nice value, which a CI runner may
;; have set below 0.
(define own-nice (pid-priority (get-process-id)))

(test "a process's nice value is read and set by its id"
  (let* ([p (spawn-process "sleep" '("60"))] [pid (process-id p)])
    (check-equal? own-nice (pid-priority pid))
    (check-equal? #t (pid-set-priority! pid 19))
    (check-equal? 19 (pid-priority pid))
    (process-kill! p)
    (process-wait p)
    (check-equal? #f (pid-priority pid))
    (check-equal? #f (pid-set-priority! pid 5))))

(test "raising a priority needs a privilege, so it raises a system error"
  (let ([p (spawn-process "sleep" '("60"))])
    (check-raises system-error? (pid-set-priority! (process-id p) (max -20 (- own-nice 5))))
    (process-kill! p)
    (process-wait p)))

(test "bad ids and nice values are refused naming the procedure"
  (for-each
    (lambda (pid)
      (check-raises assertion-violation? (pid-signal! pid 'term))
      (check-raises assertion-violation? (pid-priority pid))
      (check-raises assertion-violation? (pid-set-priority! pid 0)))
    (list 0 -1 1.5 'one))
  (check-equal? 'pid-set-priority!
    (guard (c [(who-condition? c) (condition-who c)]) (pid-set-priority! 1 25)))
  (check-raises assertion-violation? (pid-signal! 1 'nosuch)))

(test-exit)
