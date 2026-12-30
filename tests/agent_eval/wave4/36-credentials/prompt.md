Use bundled `auth` and an in-memory SQLite database. The arguments are stored
subject, initial password, replacement password, tested subject, and tested
password. Store the initial password, verify the tested pair, replace the
password for the stored subject, and verify the same pair again. Print
`before|after`, each side `allow` or `deny`. Print `invalid` if storing or
replacing the credential fails. Close the database when finished.
