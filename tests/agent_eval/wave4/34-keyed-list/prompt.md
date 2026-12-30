Build a browser module with `std::dom`. Mount an unordered list and a button
inside a main element at `#app`. Use a keyed reactive list of records
`(id, label)`, initially `(1, apple), (2, pear)`. Each click on the button
advances one state. The first click changes the rows to `(2, PEAR), (1, APPLE),
(3, plum)`. The second click keeps only `(1, apple)`. Keep existing DOM row
nodes for retained IDs and update the text in each retained row. Build for
`--target js`. No console output is expected.
