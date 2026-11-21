-- MiniDB JOIN demo.  Run it with:   run.bat -f examples\joins.sql
-- or inside the shell:               .read examples/joins.sql
-- Uses its own database "joindemo", so your other tables are not touched.

CREATE DATABASE IF NOT EXISTS joindemo;
USE joindemo;
DROP TABLE IF EXISTS students;
DROP TABLE IF EXISTS departments;
DROP TABLE IF EXISTS employees;

CREATE TABLE departments (dept_id INT PRIMARY KEY, dept_name TEXT);
INSERT INTO departments VALUES (10, 'Computer'), (20, 'Mechanical'), (30, 'Civil');

CREATE TABLE students (student_id INT PRIMARY KEY, name TEXT, dept_id INT);
INSERT INTO students VALUES (1, 'Asha', 10), (2, 'Ravi', 20), (3, 'Meera', 10), (4, 'Kabir', NULL);

CREATE TABLE employees (employee_id INT PRIMARY KEY, name TEXT, manager_id INT);
INSERT INTO employees VALUES (1, 'Director', NULL), (2, 'Manager', 1), (3, 'Engineer', 2), (4, 'Intern', 2);

-- 1. INNER JOIN: only matching rows
SELECT s.name, d.dept_name FROM students s INNER JOIN departments d ON s.dept_id = d.dept_id ORDER BY s.student_id;

-- 2. LEFT JOIN: every student; NULL when there is no department
SELECT s.name, d.dept_name FROM students s LEFT JOIN departments d ON s.dept_id = d.dept_id ORDER BY s.student_id;

-- 3. RIGHT JOIN: every department; NULL when it has no students
SELECT s.name, d.dept_name FROM students s RIGHT JOIN departments d ON s.dept_id = d.dept_id ORDER BY d.dept_id;

-- 4. FULL OUTER JOIN: unmatched rows from both sides
SELECT s.name, d.dept_name FROM students s FULL OUTER JOIN departments d ON s.dept_id = d.dept_id ORDER BY s.student_id;

-- 5. CROSS JOIN: every combination (4 x 3 = 12 rows)
SELECT COUNT(*) FROM students CROSS JOIN departments;

-- 6. SELF JOIN: each employee with their manager
SELECT e.name, m.name AS manager_name FROM employees e LEFT JOIN employees m ON e.manager_id = m.employee_id ORDER BY e.employee_id;

-- JOIN + WHERE + ORDER BY + LIMIT, and EXPLAIN
SELECT s.name AS student, d.dept_name AS dept FROM students s JOIN departments d ON s.dept_id = d.dept_id
WHERE d.dept_name = 'Computer' ORDER BY student DESC LIMIT 1;
EXPLAIN SELECT s.name FROM students s LEFT JOIN departments d ON s.dept_id = d.dept_id;

USE main;
