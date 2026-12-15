import React from 'react';
import { createRoot } from 'react-dom/client';
import { GraphiQL } from 'graphiql';
import { buildSchema } from 'graphql';
import 'graphiql/style.css';

const endpoint =
  new URLSearchParams(location.search).get('endpoint') ?? 'http://127.0.0.1:18080/graphql';

/* 本地 schema：GraphiQL 拿到它就不再发内省查询拉 schema */
const schema = buildSchema(`
  type Student {
    id: Int
    student_no: String
    name: String
    gender: String
    age: Int
    major: String
    grade: String
    course: String
    score: Int
    email: String
    phone: String
  }
  type Query {
    students(table: String, id: Int, first: Int, minId: Int, maxId: Int): [Student!]!
    student(table: String, id: Int!): Student
  }
  input StudentInput {
    id: Int!
    student_no: String!
    name: String!
    gender: String!
    age: Int!
    major: String!
    grade: String!
    course: String!
    score: Int!
    email: String!
    phone: String!
  }
  input StudentUpdate {
    student_no: String
    name: String
    gender: String
    age: Int
    major: String
    grade: String
    course: String
    score: Int
    email: String
    phone: String
  }
  type Mutation {
    insertStudent(table: String, input: StudentInput!): Student
    updateStudent(
      table: String
      id: Int!
      student_no: String
      name: String
      gender: String
      age: Int
      major: String
      grade: String
      course: String
      score: Int
      email: String
      phone: String
      set: StudentUpdate
    ): Student
    deleteStudent(table: String, id: Int!): Student
  }
`);

const fetcher = async (params: Record<string, unknown>) => {
  const res = await fetch(endpoint, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(params),
  });
  return res.json();
};

const defaultQuery = `query GetStudent($id: Int! = 888888) {
  student(id: $id) {
    id
    name
    score
  }
}
`;

createRoot(document.getElementById('root')!).render(
  <GraphiQL fetcher={fetcher} schema={schema} defaultQuery={defaultQuery} />,
);
