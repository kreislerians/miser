;;;; A memory budget for each request
;;;;
;;;; Run with: miser examples/local-heaps/limits.lisp
;;;;
;;;; Eight fibers take turns on one thread, as the connections of a server do.
;;;; Each parses its input into a tree, one node a turn. The input of one of
;;;; them never ends.
;;;;
;;;; In the global heap nothing tells whose memory is whose: the program grows
;;;; until the operating system ends it, and every connection with it. Here
;;;; each fiber has a heap with a hard limit of 8 MB. The fiber that passes it
;;;; gets a STORAGE-CONDITION where it allocates, unwinds like any other error,
;;;; and its heap goes back whole. The other seven do not notice.

(eval-when (:compile-toplevel :load-toplevel :execute)
  (require "miser-fiber"))

(defun parse (nodes)
  "Build a tree of NODES nodes, or without end if NODES is NIL, yielding to the
other connections after every thousand. Return the number of nodes."
  (let ((tree '()))
    (loop :for i :from 0
          :until (eql i nodes)
          :do (push (list i (make-string 40 :initial-element #\x)) tree)
              (when (zerop (mod i 1000))
                (miser-fiber:yield-fiber)))
    (length tree)))

(defun connection (id nodes)
  "Return a function that answers connection ID, and reports what became of it."
  (lambda ()
    (handler-case (format nil "connection ~D: parsed ~D nodes" id (parse nodes))
      (storage-condition ()
        (format nil "connection ~D: refused, over its budget" id)))))

(defun megabytes (bytes)
  (/ bytes 1000000.0))

(defun serve ()
  (let ((fibers '()) (heaps '()))
    (dotimes (id 8)
      (let ((heap (miser-fiber:make-heap :name (format nil "connection ~D" id)
                                         :hard-limit 8000000)))
        (push heap heaps)
        (push (miser-fiber:make-fiber (connection id (if (= id 5) nil 20000))
                                      :heap heap)
              fibers)))
    ;; Resume each fiber in turn until all have returned.
    (loop :while fibers
          :do (dolist (fiber fibers)
                (let ((answer (miser-fiber:resume-fiber fiber)))
                  (unless (miser-fiber:fiber-alive-p fiber)
                    (let ((heap (miser-fiber:fiber-heap fiber)))
                      (format t "~A, in ~,1F MB, ~D collections of its heap~%"
                              answer
                              (megabytes (miser-fiber:heap-bytes-held heap))
                              (miser-fiber:heap-gc-count heap)))
                    (miser-fiber:release-fiber fiber))))
              (setq fibers (remove-if #'miser-fiber:fiber-released-p fibers)))
    (format t "~%Heaps still alive: ~D~%" (count-if #'miser-fiber:heap-alive-p heaps))))

(miser-fiber:with-fiber-thread ()
  (multiple-value-bind (used held) (miser-ext:dynamic-usage)
    (declare (ignore used))
    (serve)
    (miser-ext:gc)
    (format t "Memory the global heap holds: ~,1F MB before, ~,1F MB after~%"
            (megabytes held) (megabytes (nth-value 1 (miser-ext:dynamic-usage))))))
