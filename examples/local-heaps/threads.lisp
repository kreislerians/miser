;;;; Threads that do not stop each other
;;;;
;;;; Run with: miser examples/local-heaps/threads.lisp
;;;;
;;;; A collection of the global heap stops every thread, and the more threads
;;;; allocate, the more often it runs. Workers that share nothing still wait
;;;; for each other's garbage.
;;;;
;;;; Each worker below does the same job: it builds tables of records that
;;;; live for a while and drops them. With a heap of its own, a worker's
;;;; collections are its own business, and the global heap is never collected.

(eval-when (:compile-toplevel :load-toplevel :execute)
  (require "miser-fiber"))

(defun job (n)
  "Build a table of 30,000 records and reduce it to a number."
  (let ((records (make-array 30000)))
    (dotimes (i (length records))
      (setf (svref records i) (list i (make-string 24 :initial-element #\r))))
    (let ((sum n))
      (dotimes (i (length records) sum)
        (incf sum (first (svref records i)))))))

(defun work (jobs localp)
  (cond (localp
         (let ((heap (miser-fiber:make-heap)) (sum 0))
           (unwind-protect
                (miser-fiber:with-heap (heap)
                  (dotimes (i jobs) (incf sum (job i))))
             (miser-fiber:release-heap heap))
           sum))
        (t (let ((sum 0))
             (dotimes (i jobs sum) (incf sum (job i)))))))

(defun seconds (workers jobs localp)
  "Return how long WORKERS threads take for JOBS jobs each."
  (let* ((start (get-internal-real-time))
         (threads (loop :repeat workers
                        :collect (miser-thread:make-thread
                                  (lambda () (work jobs localp))))))
    (mapc #'miser-thread:join-thread threads)
    (/ (- (get-internal-real-time) start) 1000000.0)))

(format t "threads   global heap   local heaps~%")
(dolist (workers '(1 2 4 8))
  (format t "~7D ~10,2F s ~11,2F s~%"
          workers (seconds workers 200 nil) (seconds workers 200 t)))
