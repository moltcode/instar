# Index a directory of text files

Accept a directory path and an output file path. Find regular files immediately
inside the directory whose names end in `.txt` (including hidden files). Omit
subdirectories. Write a UTF-8 report containing `name<TAB>byte-count<LF>` for each
file, sorted by name, replacing any existing report. For no matches write an empty
report. Print the number of matching files followed by LF. The report is outside
the input directory. No symlinks or special files are in the input.
Example: a file `a.txt` containing `é` produces `a.txt<TAB>2<LF>`.
