;;;; Workers that share nothing
;;;;
;;;; Run with: miser examples/local-heaps/messages.lisp
;;;;
;;;; Four worker threads count the words of the chunks of text they are sent,
;;;; each in a heap of its own, and send back a hash table of the counts. A
;;;; message is a copy: the chunk that arrives is local to the worker, and the
;;;; table that comes back is local to the coordinator. No lock guards any of
;;;; the data, since no two threads can reach the same object, and the
;;;; statistics at the end show it: no heap shared a byte, and the global
;;;; heap was not collected once.

(eval-when (:compile-toplevel :load-toplevel :execute)
  (require "miser-fiber"))

(defstruct (worker (:copier nil) (:predicate nil))
  (heap (miser-fiber:make-heap :hard-limit 32000000) :read-only t)
  (wakeup (miser-thread:make-semaphore) :read-only t)
  (thread nil))

(defvar *replies* (miser-thread:make-semaphore))

(defun count-words (chunk)
  (let ((counts (make-hash-table :test 'equal)))
    (dolist (line chunk counts)
      (loop :with start := 0
            :for end := (position #\Space line :start start)
            :do (incf (gethash (subseq line start end) counts 0))
            :while end
            :do (setq start (1+ end))))))

(defun run-worker (worker coordinator)
  "Answer chunks until the message :STOP. Return statistics of the heap."
  (let ((heap (worker-heap worker)))
    (unwind-protect
         (miser-fiber:with-heap (heap)
           (loop
             (miser-thread:wait-on-semaphore (worker-wakeup worker))
             (let ((chunk (miser-fiber:receive-message)))
               (when (eq chunk ':stop)
                 (return (list (miser-fiber:heap-bytes-allocated heap)
                               (miser-fiber:heap-gc-count heap)
                               (miser-fiber:heap-bytes-shared heap))))
               (miser-fiber:send-message coordinator (count-words chunk))
               (miser-thread:signal-semaphore *replies*))))
      (miser-fiber:release-heap heap))))

(defun send (worker message)
  (miser-fiber:send-message (worker-heap worker) message)
  (miser-thread:signal-semaphore (worker-wakeup worker)))

(defun chunk (n)
  "Return 2,000 lines of text, different for each N."
  (loop :for i :below 2000
        :collect (format nil "the quick brown fox ~D jumps over lazy dog ~D"
                         (mod (* i n) 7) (mod i 13))))

(defun coordinate (chunks)
  (let* ((coordinator (miser-fiber:make-heap :name "coordinator"))
         (workers (loop :repeat 4 :collect (make-worker)))
         (totals (make-hash-table :test 'equal)))
    (dolist (worker workers)
      (let ((worker worker))
        (setf (worker-thread worker)
              (miser-thread:make-thread (lambda () (run-worker worker coordinator))))))
    (miser-fiber:with-heap (coordinator)
      (dotimes (n chunks)
        (send (nth (mod n 4) workers) (chunk n)))
      (dotimes (n chunks)
        (miser-thread:wait-on-semaphore *replies*)
        (let ((counts (miser-fiber:receive-message)))
          (maphash (lambda (word count)
                     ;; TOTALS is global, so make what it keeps global too.
                     (miser-fiber:without-heap
                       (incf (gethash (copy-seq word) totals 0) count)))
                   counts))))
    (dolist (worker workers)
      (send worker ':stop))
    (format t "worker   allocated   collections   shared~%")
    (loop :for worker :in workers
          :for i :from 0
          :do (destructuring-bind (claimed collections shared)
                  (miser-thread:join-thread (worker-thread worker))
                (format t "~6D ~8D MB ~13D ~8D~%"
                        i (round claimed 1000000) collections shared)))
    (format t "coordinator shared ~D bytes~%" (miser-fiber:heap-bytes-shared coordinator))
    (miser-fiber:release-heap coordinator)
    totals))

(let ((totals (time (coordinate 400))))
  (format t "~%~D distinct words; \"fox\" ~D times~%"
          (hash-table-count totals) (gethash "fox" totals)))
