import React from 'react';
import { createRoot } from 'react-dom/client';
import { GraphiQL } from 'graphiql';
import 'graphiql/style.css';

const endpoint =
  new URLSearchParams(location.search).get('endpoint') ?? 'http://127.0.0.1:18080/graphql';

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
  <GraphiQL fetcher={fetcher} defaultQuery={defaultQuery} />,
);
