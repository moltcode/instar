# Find shortest route on a grid

Accept grid rows as separate arguments. The grid is rectangular, 1 to 20 rows and
1 to 20 columns, containing one `S`, one `E`, and only `.` or `#` elsewhere.
Move one square at a time horizontally or vertically, staying inside the grid and
avoiding `#`. Print the minimum number of moves from S to E or `unreachable`.
Example: rows `S#E` and `...` require 4 moves.
