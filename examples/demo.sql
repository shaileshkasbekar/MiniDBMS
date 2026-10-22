-- MiniDB demo script.  Run it with:   run.bat -f examples\demo.sql
-- or inside the shell:                 .read examples/demo.sql

DROP TABLE IF EXISTS students;

CREATE TABLE students (
    roll_no  INT PRIMARY KEY,
    name     VARCHAR(40) NOT NULL,
    branch   TEXT,
    year     INT,
    cgpa     DOUBLE
);

INSERT INTO students VALUES
    (101, 'Aarav',   'CSE',  4, 8.70),
    (102, 'Diya',    'IT',   4, 9.10),
    (103, 'Kabir',   'ENTC', 3, 7.45),
    (104, 'Ishita',  'CSE',  3, 8.95),
    (105, 'Vihaan',  'MECH', 2, 6.80),
    (106, 'Ananya',  'CSE',  2, NULL);

SELECT * FROM students;

-- Uses the primary-key B+ tree (point lookup)
SELECT name, cgpa FROM students WHERE roll_no = 104;

-- Filtering, sorting, limiting
SELECT roll_no, name, cgpa FROM students WHERE branch = 'CSE' AND cgpa IS NOT NULL ORDER BY cgpa DESC;
SELECT name FROM students ORDER BY name LIMIT 3;

-- Aggregates
SELECT COUNT(*), AVG(cgpa), MIN(cgpa), MAX(cgpa) FROM students;

-- Secondary index on year + query plan
CREATE INDEX idx_year ON students (year);
EXPLAIN SELECT name FROM students WHERE year >= 3 ORDER BY name;
SELECT name, year FROM students WHERE year >= 3 ORDER BY name;

-- Update and delete
UPDATE students SET cgpa = cgpa + 0.1 WHERE year = 4;
DELETE FROM students WHERE roll_no = 105;
SELECT roll_no, name, cgpa FROM students ORDER BY roll_no;

SHOW TABLES;
SHOW INDEXES;
DESCRIBE students;
