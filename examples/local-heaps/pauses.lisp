;;;; Requests beside a large cache and a thread that must not stall
;;;;
;;;; Run with: miser examples/local-heaps/pauses.lisp
;;;;
;;;; A worker thread answers requests. Each builds a few megabytes of working
;;;; data, enough to outlive several minor collections, and drops it when it
;;;; is done. The program also holds a cache that lives forever, and a second
;;;; thread that does nothing but watch the clock, as an audio callback or a
;;;; heartbeat would. Every collection of the global heap stops that thread.
;;;;
;;;; The same requests then run in a local heap each. Their garbage is
;;;; collected on the worker's own time and returned when the request ends,
;;;; so the global heap sees nothing to collect.

(eval-when (:compile-toplevel :load-toplevel :execute)
  (require "miser-fiber"))

(defvar *cache* (make-hash-table :test 'equal))
(defvar *stop* nil)

(defun fill-cache (entries)
  (dotimes (i entries)
    (setf (gethash (format nil "key-~D" i) *cache*)
          (make-array 32 :initial-element i))))

(defun request (n)
  "Build a table of 30,000 records, as a parser or a query would, and reduce it
to a number."
  (let ((records (make-array 30000)))
    (dotimes (i (length records))
      (setf (svref records i)
            (list i (make-string 24 :initial-element #\r) (gethash "key-7" *cache*))))
    (let ((sum n))
      (dotimes (i (length records) sum)
        (incf sum (first (svref records i)))))))

(defun watch-clock ()
  "Read the clock until *STOP*. Return the longest time between two readings
and how many were more than a millisecond apart."
  (let ((last (get-internal-real-time)) (longest 0) (late 0))
    (declare (fixnum last longest late))
    (loop :until *stop*
          :do (let* ((now (get-internal-real-time))
                     (gap (- now last)))
                (declare (fixnum now gap))
                (when (> gap longest) (setq longest gap))
                (when (> gap 1000) (incf late))
                (setq last now)))
    (list longest late)))

(defun serve (requests heap-options)
  "Answer REQUESTS requests: in the global heap if HEAP-OPTIONS is :GLOBAL, or
each in a heap made with HEAP-OPTIONS."
  (let ((sum 0))
    (dotimes (i requests sum)
      (incf sum
            (cond ((listp heap-options)
                   (let ((heap (apply #'miser-fiber:make-heap heap-options)))
                     (unwind-protect (miser-fiber:with-heap (heap) (request i))
                       (miser-fiber:release-heap heap))))
                  (t (request i)))))))

(defun run (label requests heap-options)
  (setq *stop* nil)
  (let ((clock (miser-thread:make-thread #'watch-clock))
        (worker (miser-thread:make-thread
                 (lambda () (time (serve requests heap-options))))))
    (miser-thread:join-thread worker)
    (setq *stop* t)
    (destructuring-bind (longest late) (miser-thread:join-thread clock)
      (format t "~A: longest stall of the clock thread ~,2F ms, ~D over 1 ms~2%"
              label (/ longest 1000.0) late))))

(fill-cache 400000)
(miser-ext:gc :full t)
(format t "Cache: ~D MB live~2%" (round (miser-ext:dynamic-usage) 1000000))
(run "Global heap" 500 ':global)
(run "A local heap per request" 500 '())
;; A request that fits its budget needs no collection at all.
(run "A local heap per request, never collected" 500
     '(:gc-threshold 0 :hard-limit 16000000))
