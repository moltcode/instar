# Encode runs of characters

Accept one UTF-8 argument. Run-length encode adjacent equal Unicode scalars. A run
is printed as `count:character`; separate runs with commas and end with a newline.
The input contains no commas, colons or line breaks and has at most 256 scalars.
For empty input print an empty line. Example: `aaéééa` prints `2:a,3:é,1:a`.
