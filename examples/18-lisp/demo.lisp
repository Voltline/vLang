; recursion
(define (fact n) (if (< n 2) 1 (* n (fact (- n 1)))))
(display "10! =" (fact 10) "and 20! =" (fact 20))

(define (fib n) (if (< n 2) n (+ (fib (- n 1)) (fib (- n 2)))))
(display "fib 20 =" (fib 20))

; higher-order functions
(define (map f xs) (if (null? xs) '() (cons (f (car xs)) (map f (cdr xs)))))
(define (filter p xs)
  (cond ((null? xs) '())
        ((p (car xs)) (cons (car xs) (filter p (cdr xs))))
        (else (filter p (cdr xs)))))
(define (range a b) (if (> a b) '() (cons a (range (+ a 1) b))))
(display "squares of evens:" (map (lambda (x) (* x x)) (filter (lambda (x) (= 0 (remainder x 2))) (range 1 10))))

; closures with private state
(define (make-counter)
  (let ((n 0))
    (lambda () (set! n (+ n 1)) n)))
(define c1 (make-counter))
(define c2 (make-counter))
(c1) (c1)
(display "counters:" (c1) (c2))

; a tail-recursive loop 100000 steps deep runs in constant stack
(define (count-down n acc) (if (= n 0) acc (count-down (- n 1) (+ acc 1))))
(display "tail calls:" (count-down 100000 0))

; quoting and data
(display "quoted:" '(a (b c) "str" 42 #t))
(display "error next:")
(car '())
